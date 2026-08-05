# Aurora D3D11 user-mode display driver (UMD)

A D3D11 **UMD** for the Apple M2 Pro (G14S B1) GPU on Windows 11 ARM64 —
the DLL that the *system* `d3d11.dll` loads through the adapter's
`UserModeDriverName` registry value and drives through the
`D3D11DDI_DEVICEFUNCS` vtable.

> **Proof level.** This tree compiles and links to an ARM64 PE, its exports and
> imports are audited, and its portable cores pass host tests under ASan/UBSan.
> **It has never been loaded by a D3D runtime, and it cannot be**, because a
> UMD is inert without a WDDM render miniport and this project has none. Every
> rendering entry point in the table is a trap that reports `E_NOTIMPL`.
> Nothing here renders anything.

---

## 1. The architecture decision

The brief was "based on DXVK". After evaluating both candidates against the
pinned toolchain, the recommendation is:

> **Base the UMD on Mesa's `src/gallium/frontends/d3d10umd` frontend plus the
> Mesa `asahi` Gallium driver — not on DXVK.**
> **Keep DXVK's `dxbc-spirv` as the shader front end for the SM5 milestone.**

That is a split decision, and the split is the interesting part.

### 1.1 Why not DXVK — and the strongest version of the DXVK idea

DXVK is a **runtime** replacement: it exports `D3D11CreateDevice` and
implements the `ID3D11Device` COM API. A UMD lives one layer *below* the
runtime. Wiring DXVK in as-is would mean
`d3d11.dll → DDI → re-synthesise D3D11 API calls → DXVK → Vulkan`, which
reconstructs the validation and state tracking the runtime has already done.
That much is a straightforward layering inversion and is not worth arguing
about.

But there is a stronger version of the idea that deserves a real answer:
**skip DXVK's COM layer and use its Vulkan backend as a library** —
`d3d11.dll → DDI → new code → DxvkContext → Vulkan → Honeykrisp`. That is not
inverted, and it would inherit DXVK's mature Vulkan backend.

Three things kill it, in increasing order of severity.

**(a) The reuse is smaller than it looks.** MEASURED on the pinned checkout
(`$TOOLCHAINS/src/dxvk`, `1a5919b`): `src/d3d11` is 32,325 lines and `src/dxvk`
is 73,262. The 32k that would be replaced by DDI code is precisely the layer
that encodes D3D11 *API* semantics. The DDI's semantics are different in kind:
the runtime pre-validates, pre-decomposes state, sizes every driver-private
allocation through `pfnCalcPrivate*Size`, and owns the lifetime of every
object. Almost none of `src/d3d11`'s design survives that; it would be a
rewrite wearing a rename.

**(b) Presentation is entirely new code either way.** DXVK presents through its
own DXGI implementation and Vulkan WSI. Under a real UMD, present goes through
the DXGI DDI (`pfnPresent`, `pfnBlt`) and the runtime's `pfnPresentCb` to a
dxgkrnl-managed primary. There is no DXVK code for that path because DXVK never
has to have any.

**(c) The decisive one: two allocators for one GPU.** Under a UMD, every
resource is allocated by the runtime through `pfnAllocateCb` / `D3DKMTCreateAllocation`,
which route to **dxgkrnl** and thence to the miniport. Honeykrisp on Windows,
in this project's own port, does not go anywhere near dxgkrnl — it opens the
AGX render node directly (`gpu/honeykrisp-port/patches/0008-x64-missing-winsys-source-files.patch`
defaults `path = "\\\\.\\AGXKMD"`). So a Vulkan-backed UMD would have the D3D
runtime allocating through dxgkrnl and Vulkan allocating through the AGXKMD
ioctls, with neither able to see the other's memory. Primaries, shared
resources and cross-adapter resources would be unreachable. Fixing that means
either porting Honeykrisp's whole allocator onto D3DKMT — a second deep Mesa
port — or making the miniport and AGXKMD the same allocator. Either way the
"we already have Vulkan working" saving evaporates for everything that touches
memory, which is most of a UMD.

Point (c) applies to *any* Vulkan-backed UMD, so it is not an argument against
DXVK specifically; it is an argument against the whole "reuse the working
Vulkan stack" instinct at this layer. It is worth stating plainly because that
instinct is otherwise very reasonable.

### 1.2 What Mesa's `d3d10umd` actually gives us (and what it does not)

All of the following is **MEASURED** by reading the tree at this project's
pinned Mesa commit `47c7d2f27d3718c43a4c8acee63d6883ecb0fe01`
(`gpu/honeykrisp-port/build-windows.sh:8`), in
`/Users/dj/Developer/Asahi/repos/mesa-upstream`:

| Fact | Evidence |
| --- | --- |
| The frontend exists and is 11,651 lines | `src/gallium/frontends/d3d10umd/` |
| It implements the real entry points | `Adapter.cpp:230` `OpenAdapter10_2`, `:111` `OpenAdapter10`, `:90-92` the adapter funcs |
| It is actively maintained upstream | most recent touches `0f320b7a1db`, `b21c453c965`; 57 commits total |
| It builds with **mingw + SDK/DDK 10.0.26100.0** — our exact pin | commit `2a0a5a3e3f1 "d3d10umd: Fixes building with mingw/gcc and windows sdk/ddk 10.0.26100.0"`; recipe in `src/gallium/targets/d3d10umd/README.md` |
| It exports its own `D3DKMT*` implementations | `src/gallium/targets/d3d10umd/d3d10.def.in`, backed by `D3DKMT.cpp` (725 lines) |
| **It is D3D10.0 DDI only** | `State.h:39-40` — `#define SUPPORT_D3D10_1 0`, `#define SUPPORT_D3D11 0` |
| **It never fills `D3D11DDI_DEVICEFUNCS`** | `Device.cpp:112-126` `CreateDevice` has no `D3D11_0_DDI_INTERFACE_VERSION` case at all |
| Its shader path is DXBC → TGSI | `ShaderParse.c` (610) + `ShaderTGSI.c` (2,306); `frontends/d3d10umd/README.md`: *"It still uses TGSI, not not NIR"* |
| It has only ever driven software rasterizers | same README: *"Currently it only supports SW rasterizers"* |

And on the driver side:

| Fact | Evidence |
| --- | --- |
| The `asahi` Gallium driver exists, 13,352 lines | `src/gallium/drivers/asahi/` |
| It accepts **TGSI** graphics shaders via `tgsi_to_nir` | `agx_state.c:1876-1878` |
| It does **not** accept TGSI compute | `agx_state.c:1980` — `assert(cso->ir_type == PIPE_SHADER_IR_NIR && "TGSI kernels unsupported")` |
| It advertises NIR only | `agx_pipe.c:1957` — `caps->supported_irs = (1 << PIPE_SHADER_IR_NIR)` |

So the honest summary is: **`d3d10umd` gives us the DDI *shape*, not D3D11.**
Feature level 10_0 is nearly free; 10_1 is a compile flag plus finishing code
that already exists but is disabled; **11_0 means writing
`D3D11DDI_DEVICEFUNCS` — 150 function pointers — essentially from scratch**,
plus a DXBC SM5 path, because TGSI cannot express compute on `asahi`.

### 1.3 Why that still wins

1. **One tree, already cross-built.** This project already builds Mesa for
   Windows ARM64 with llvm-mingw at a pinned commit
   (`gpu/honeykrisp-port/build-windows.sh`). The frontend and the driver would
   live in that same tree, with the same meson cross-file and the same pin.
2. **`src/asahi/lib` is already ported.** `agx_device` / `agx_bo` are shared
   between Honeykrisp and the `asahi` Gallium driver, and this project already
   has a Windows winsys for them (`gpu/honeykrisp-port/patches/0005-winsys-win.patch`).
   The Gallium driver inherits that port. This is the single biggest piece of
   reuse in the whole comparison, and DXVK has no equivalent.
3. **`D3DKMT.cpp` is a ready-made KMD-free seam.** The `d3d10umd` target ships
   its own software implementation of the D3DKMT surface. That is exactly the
   "clean seam rather than a cliff" the brief asks for: the UMD can be brought
   up against a software KMT shim and later switched to `gdi32`'s real
   `D3DKMT*` when the miniport exists.
4. **Licence and repo policy.** Mesa is MIT, matching `LICENSES.md`'s
   preference for new original work. DXVK is zlib — also fine, so this is a
   tiebreak, not a deciding factor.

### 1.4 Where DXVK stays in the design

DXVK's **`dxbc-spirv`** (its own meson subproject as of the pinned checkout) is
the best available DXBC SM5 front end, and it is not wasted. Mesa has
`spirv_to_nir`. So the shader path for the SM5 milestone is:

```
DXBC (SM5) → dxbc-spirv → SPIR-V → spirv_to_nir → NIR → asahi
```

which reaches compute and tessellation without writing a DXBC decoder, and
without inheriting TGSI's inability to express compute on this driver. The
licences compose (zlib into MIT is fine); the two would ship in one DLL.

That is the part of "based on DXVK" that is genuinely right, and it should be
kept.

### 1.5 What would change this recommendation

Stated as falsifiable claims, strongest first:

- **If Milestone 0 shows dxgkrnl on 26200 ARM64 refuses to bind a UMD that
  does not fill `D3D11DDI_DEVICEFUNCS`**, the incremental feature-level plan
  collapses: we would be writing all 150 entries on day one either way, and
  `d3d10umd`'s D3D10-only frontend would stop being a head start. DXVK's
  backend becomes relatively more attractive at that point.
- **If the memory-allocator problem in §1.1(c) turns out to be avoidable** —
  e.g. if the miniport can expose AGXKMD allocations to dxgkrnl cheaply enough
  that Honeykrisp needs no change — then a Vulkan-backed UMD regains most of
  its appeal, and the choice becomes close.
- **If the `asahi` Gallium driver proves materially less complete than
  Honeykrisp on G14X**, the Gallium backend loses its advantage. Both share
  `src/asahi/lib` and the compiler, so this is a question about `agx_state.c`
  coverage specifically.
- **If the concurrent DXVK bring-up reports that DXVK-as-a-runtime already
  works well on this guest**, that does *not* change this decision — it changes
  the priority. DXVK-as-runtime is a different and much cheaper product than a
  UMD, and shipping it is the right way to make DX11 applications run while the
  UMD is built. It is not a substitute for a UMD (no DWM acceleration, no
  system-wide D3D11, no D3D9/D3D12-on-the-same-adapter).

---

## 2. The KMD dependency, scoped

**A UMD is inert without a WDDM render miniport.** `pfnAllocateCb`,
`pfnDeallocateCb`, `pfnRenderCb`, `pfnPresentCb` and every `D3DKMT*` call the
UMD makes route through dxgkrnl to a miniport. Today this project has:

- `drivers/AppleDisplay` — a **KMDOD**. It calls
  `DxgkInitializeDisplayOnlyDriver` (`drivers/AppleDisplay/AppleDisplay.c:2984`)
  with `KMDDOD_INITIALIZATION_DATA`, and reports
  `Caps->WDDMVersion = DXGKDDI_WDDMv1_2` (`AppleDisplay.c:999`). A KMDOD has no
  render DDI by construction.
- `drivers/AppleAgxGpu` — a **KMDF** driver with a bespoke ioctl surface
  (`\\.\AGXKMD`, 23 ioctls mirroring Mesa's `asahi_drm.h`). Its INF is
  `Class=Display` (`AppleAgxGpu.inx:45-46`) but it is not a miniport and
  **dxgkrnl knows nothing about it**.

### 2.1 WDDM version to target

MEASURED from the pinned headers:

- SDK 26100.6584 `shared/d3dukmdt.h:82` — `DXGKDDI_INTERFACE_VERSION` is
  `DXGKDDI_INTERFACE_VERSION_WDDM3_2` (`0x11007`, `:54`).
- WDK 26100.6584 `shared/d3dkmddi.h:2386-2403` — the `DXGKDDI_WDDMv*` ladder
  runs `WDDMv1_2 = 0x1200` … `WDDMv3_2 = 0x3200`, with
  `DXGKDDI_WDDM_LATEST = DXGKDDI_WDDMv3_2`.

**Recommendation: target WDDM 2.0 semantics, built against the 26100 headers.**
Reasoning (from Windows driver-model knowledge, not from something read in
these headers): WDDM 2.0 is the version at which GPU virtual addressing became
the model rather than the patch-location model, and the AGX GPU *is* a
GPU-VA device — `drivers/AppleAgxGpu` already implements a 3-level UAT with 63
user contexts. Emulating the pre-2.0 patch/allocation-list model on top of a
GPU-VA MMU would be strictly more work and would then have to be undone.
Targeting below 2.0 also forecloses the DX12 path permanently.

### 2.2 Mandatory vs optional `DxgkDdi*` surface

MEASURED: `DRIVER_INITIALIZATION_DATA` is `km/dispmprt.h:2690-3043` — 353 lines
of function pointers. The render-critical members and their exact lines:

| Member | Line | Role |
| --- | --- | --- |
| `DxgkDdiCreateAllocation` | `:2711` | back a D3D resource with memory |
| `DxgkDdiPatch` | `:2717` | patch allocation references into the DMA buffer |
| `DxgkDdiSubmitCommand` | `:2718` | hand a DMA buffer to the engine |
| `DxgkDdiBuildPagingBuffer` | `:2720` | map/unmap/transfer for the video memory manager |
| `DxgkDdiRender` | `:2750` | translate the UMD's command buffer to a DMA buffer |
| `DxgkDdiPresent` | `:2751` | build the present DMA buffer |
| `DxgkDdiCreateContext` | `:2765` | per-context engine state |

**What is genuinely optional** (reasoning from the driver model, to be
confirmed against the DDI reference before implementation): everything in the
VidPN/display half — a render-only miniport reports zero video-present sources
and targets and does not implement `DxgkDdiCommitVidPn` and friends. Also
optional early: GPU preemption, engine reset beyond a stub, hardware queues,
and the ETW/counter surfaces.

### 2.3 Extend `AppleDisplay`, or add a separate render miniport?

**Recommendation: a separate render-only miniport, alongside AppleDisplay.**

This is not a fresh judgement — `drivers/AppleDisplay` was already designed for
it. `AppleDisplayGpuInterface.h:28-35` states the model outright:

> *"AppleDisplay is a display-only adapter; the render driver is expected to
> come up as a render-only adapter. Windows itself composes the two through
> cross-adapter resources (the hybrid-graphics path). This private interface
> exists for what dxgkrnl does NOT broker on this platform: scanout placement
> and DART mapping of render-owned pages."*

Concretely:

- **VidPN/scanout ownership is not arbitrated** — it is not shared. AppleDisplay
  keeps the single fixed 3024×1964 VidPN and the POST display ownership it
  takes via `DxgkCbAcquirePostDisplayOwnership` (`AppleDisplay.c:509`, with the
  first-hardware-run risk noted at `:500-508`). The render miniport reports no
  video-present sources at all.
- **Composition happens above both**, through the OS cross-adapter resource
  path, exactly as on a hybrid laptop.
- **The private v1/v2 GPU interface already exists** for the one thing dxgkrnl
  will not broker here: getting render-owned pages DART-mapped for scanout.
- **The do-not-regress rule survives.** Converting the KMDOD into a full
  render+display miniport would put every render bug in the path of the only
  working display. AppleDisplay's own `StartDevice` fails closed so BasicDisplay
  keeps the panel (`AppleDisplay/README.md:33-35`); a combined driver throws
  that away.

### 2.4 Can the miniport be a thin shim over `\\.\AGXKMD`?

**Yes for stages 1–2, and this is the single most valuable scoping decision
available**, because it is what makes the UMD testable before a real miniport
exists.

The AGXKMD ioctl surface already has the primitives a miniport needs — GPU VA
(`VM_CREATE`/`VM_BIND` over a real UAT), BO lifecycle (`GEM_CREATE`/`GEM_MMAP`/
`GEM_CLOSE`), queues (`QUEUE_CREATE`), async submit (`SUBMIT`) and
binary/timeline syncobjs. A miniport that forwards `DxgkDdiCreateAllocation` →
`GEM_CREATE`, `DxgkDdiBuildPagingBuffer` → `VM_BIND`, `DxgkDdiSubmitCommand` →
`SUBMIT`, and completion → syncobj signal is a real driver that reuses
everything already written.

Two things it cannot do that way, and they should be planned for, not
discovered:

- **Paging and eviction.** dxgkrnl's video memory manager expects to move
  allocations. AGXKMD BOs are `MmAllocatePagesForMdlEx` with
  `MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS` and are pinned for life. Stage 1
  should report a segment that never evicts; real paging is stage 3.
- **A kernel-mode caller.** The ioctls are `METHOD_BUFFERED` with
  `ProbeForRead`/`ProbeForWrite` on user pointers. A miniport calling them
  in-kernel needs an internal entry point, not `DeviceIoControl`. The clean
  version is to refactor `AppleAgxGpu`'s ioctl handlers so the miniport calls
  the handler functions directly and the ioctl layer becomes one of two callers
  — the driver is already structured that way (`src/portable/` and `cores/` are
  already separated from the WDF glue).

### 2.5 Signing

MEASURED from the existing packaging: `AppleAgxGpu` is embed-signed on the
macOS host with `osslsigncode` and then catalogued inside a WinPE QEMU VM
(`tools/internal/driver/build-apple-agx-gpu-package.sh`,
`make-apple-agx-gpu-catalog-qemu.sh`), using the WDK's
`OEM_Test_Cert_2017` lab certificate.

**A WDDM render miniport needs nothing additional from that pipeline** — it is
an ordinary `Class=Display` kernel driver as far as MakeCat/SignTool are
concerned. What it *does* additionally require, at install time on the target
(reasoning from the driver model, to be verified before first install):

- test signing enabled, as today; and
- **the UMD DLLs must be catalogued members too.** `UserModeDriverName` points
  at a file in the driver store; the INF must `CopyFiles` it and the CDF must
  cover it, or the package fails INF validation. That is a change to the CDF,
  not to the signing mechanism.

There is no HAL-extension-style special policy here — that applies to
`drivers/AicHal`, not to display drivers.

---

## 3. Staged plan

Each milestone is independently verifiable, and the verification is named.

### Milestone 0 — *Does the runtime bind us at all?* **(first observable value)**

Register a **display-only stub adapter** that carries a `UserModeDriverName`
pointing at this DLL, on a **throwaway installation** — never on J414s — and
observe whether `d3d11.dll` calls `OpenAdapter10_2` and
`pfnGetSupportedVersions`.

- **Verifiable by:** the DLL's own logging plus `d3d11.dll`'s behaviour.
  Success is `OpenAdapter10_2` being entered; the interesting result is which
  interface versions the runtime then offers `CreateDevice`.
- **Why first:** it answers §1.5's decisive question — whether a D3D10-DDI-only
  UMD can bind at all on 26200 ARM64 — for a few days of work, before any large
  commitment. It is the cheapest possible test of the whole architecture.
- **It produces something visible on day one**: a real answer about the
  runtime's contract that is currently guesswork.

### Milestone 1 — Software-backed device, no KMD

Compose this DDI layer with Mesa `d3d10umd` + `llvmpipe` and the target's
software `D3DKMT` shim. A D3D11 device is created and clears a render target,
entirely in software.

- **Verifiable by:** Mesa's own `src/gallium/targets/d3d10umd/tests/tri.cpp`,
  plus `gpu/dxvk-port/samples/d3d11-triangle.cpp`.
- **Value:** proves the DDI plumbing end-to-end with zero hardware risk, and
  establishes the seam that the KMD later replaces.

### Milestone 2 — Render miniport, shim over AGXKMD

The thin miniport of §2.4. `D3DKMTCreateDevice`/`CreateAllocation`/
`SubmitCommand` reach real AGX memory.

- **Verifiable by:** a D3DKMT-only probe (no D3D11) that allocates, maps,
  submits an empty command buffer and waits a fence — the direct analogue of
  the existing `drivers/AppleAgxGpu/tools/agx-hardware-probe.c`, one layer up.
- **Blocked on:** `AppleAgxGpu` proving `GET_PARAMS` and firmware boot on real
  hardware, which is itself still pending (`drivers/AppleAgxGpu/README.md:210-212`).

### Milestone 3 — Feature level 10_0 on hardware

Swap `llvmpipe` for the `asahi` Gallium driver. DXBC → TGSI → `tgsi_to_nir` →
AGX. First triangle from the real GPU.

- **Verifiable by:** the same triangle sample, plus a golden-image comparison
  in the style of `gpu/dxil-corpus/golden/`.

### Milestone 4 — Feature level 10_1, then the D3D11 DDI

Enable `SUPPORT_D3D10_1`; then write `D3D11DDI_DEVICEFUNCS` for real, on the
skeleton in this directory. Compute, UAVs, tessellation.

- **Verifiable by:** the signed DXIL/DXBC corpus this project already pins
  (`gpu/dxil-corpus/`) and its exact-value oracles.

### Milestone 5 — SM5 shaders via `dxbc-spirv`

DXBC → SPIR-V → `spirv_to_nir`. Feature level 11_0.

### Milestone 6 — DWM off WARP

Present path, cross-adapter resources with AppleDisplay, real paging.

---

## 4. What is in this directory

```
umd/
├── core/                        portable, host-tested, no Windows dependency
│   ├── aurora_umd_ddi.[ch]      DDI interface-version negotiation
│   ├── aurora_umd_format.[ch]   DXGI_FORMAT description and caps
│   └── aurora_umd_objsize.[ch]  overflow-checked private-size arithmetic
├── ddi/                         Windows/DDI layer (needs the WDK)
│   ├── aurora_ddi.h
│   ├── aurora_adapter.c         OpenAdapter10 / OpenAdapter10_2, adapter funcs
│   ├── aurora_device.c          pfnCalcPrivateDeviceSize / pfnCreateDevice
│   ├── aurora_devicefuncs.c     the 150-entry D3D11DDI_DEVICEFUNCS table
│   ├── aurora_devicefuncs_gen.inc   GENERATED from the pinned WDK header
│   ├── aurora_dxgi.c            DXGI DDI base functions
│   ├── aurora_trap.c            typed traps for unimplemented entries
│   └── AuroraD3D11.def          exports
├── tools/gen-devicefuncs.py     table generator (+ --check for staleness)
├── tests/run-host-tests.sh
└── build-macos.sh               llvm-mingw ARM64 cross-build
```

### 4.1 Pinned build inputs

| Input | Version | Path |
| --- | --- | --- |
| WDK | **26100.6584** | `$AURORA_ASAHI_WORKSPACE/build/deps/wdk-arm64-26100.6584/package/c/Include/10.0.26100.0` |
| Windows SDK | **26100.6584** | `.../windows-sdk-cpp-26100.6584/package/c/Include/10.0.26100.0` |
| Toolchain | llvm-mingw **20260616** (clang 22.1.8) | `$TOOLCHAINS/llvm-mingw` |
| DDI header minors | `D3D10DDI_MINOR_HEADER_VERSION 2`, `D3D11DDI_MINOR_HEADER_VERSION 3` | `ddi/aurora_ddi.h` |

**Toolchain choice.** llvm-mingw, matching every other *user-mode* Windows
artifact in this project (Honeykrisp, DXVK, vkd3d-proton). The kernel drivers
use clang-cl/`aarch64-pc-windows-msvc`; a UMD is an ordinary user-mode DLL.

### 4.2 MEASURED build facts (2026-08-05, this host)

- **mingw-w64 ships none of the DDI headers.** `d3d10umddi.h`, `d3dkmthk.h`,
  `d3dkmdt.h`, `d3dukmdt.h`, `d3dkmddi.h`, `dxgiddi.h` and `dxmini.h` are all
  absent from `$TOOLCHAINS/llvm-mingw/aarch64-w64-mingw32/include`. They are
  staged from the pinned WDK+SDK by `build-macos.sh`. Mesa documents the same
  list for the same SDK/DDK version in
  `src/gallium/targets/d3d10umd/README.md`.
- **`winapifamily.h` and `d3d9types.h` must NOT be staged.** mingw has its own;
  the SDK's `winapifamily.h` includes `winpackagefamily.h`, which mingw lacks,
  and staging it breaks `windows.h` outright.
- **`WIN32_LEAN_AND_MEAN` must not be defined.** With it, 20
  `unknown type name 'NTSTATUS'` errors come out of `d3dkmddi.h:1297` onwards.
  Mesa works around this by `#define NTSTATUS LONG`
  (`include/winddk/winddk_compat.h:150-151`); pulling in the real declaration
  is preferable to redefining an OS type.
- **ARM64 DDI struct sizes**, measured by compiling against the pinned headers:

  | Struct | bytes | pointers |
  | --- | --- | --- |
  | `D3D11DDI_DEVICEFUNCS` | 1200 | **150** |
  | `D3D11_1DDI_DEVICEFUNCS` | 1240 | 155 |
  | `D3D10_1DDI_DEVICEFUNCS` | 824 | 103 |
  | `D3D10DDI_DEVICEFUNCS` | 808 | 101 |
  | `D3D10_2DDI_ADAPTERFUNCS` | 40 | 5 |
  | `D3D10DDIARG_OPENADAPTER` | 40 | — |
  | `D3D10DDIARG_CREATEDEVICE` | 88 | — |
  | `DXGI1_1_DDI_BASE_FUNCTIONS` | 64 | 8 |

  These are asserted at compile time in `ddi/aurora_adapter.c`, so a WDK bump
  that changes any of them is a build failure rather than a corruption.

### 4.3 Build and test

```console
umd/build-macos.sh          # -> build/aurora-umd/AuroraD3D11.dll (ARM64)
sh umd/tests/run-host-tests.sh
```

Current status, both MEASURED on this host:

- `build-macos.sh` produces `IMAGE_FILE_MACHINE_ARM64` + `IMAGE_FILE_DLL`,
  exporting exactly `OpenAdapter10` and `OpenAdapter10_2`, importing only
  `KERNEL32.dll` and the UCRT `api-ms-win-crt-*` set.
- `run-host-tests.sh` passes 15 suites, then re-runs all of them under
  ASan/UBSan, then verifies the generated device-function table is not stale.

---

## 5. What is implemented, and what is a stub

**Implemented and real:**

- `OpenAdapter10`, `OpenAdapter10_2`, `pfnGetSupportedVersions`, `pfnGetCaps`,
  `pfnCloseAdapter`.
- `pfnCalcPrivateDeviceSize`, `pfnCreateDevice`, `pfnDestroyDevice`,
  `pfnRelocateDeviceFuncs`.
- `pfnCheckFormatSupport`, `pfnCheckMultisampleQualityLevels`,
  `pfnCheckCounterInfo`, `pfnCheckCounter`, `pfnSetTextFilterSize`.
- All eight DXGI DDI base functions — as *honest refusals*, not as no-ops.

**Stubbed, and deliberately so:** the other 143 entries of
`D3D11DDI_DEVICEFUNCS` — every draw, dispatch, resource, view, shader, sampler,
query and map entry point. Each holds a typed trap that reports `E_NOTIMPL`
through the runtime's `pfnSetErrorCb`. A driver that returned silently here
would produce corrupt rendering; a driver with `NULL` entries would fault
inside the application. Refusing loudly is the only correct third option.

`CreateDevice` deliberately does **not** open a kernel channel or stand up a
backend: `pKTCallbacks` route to dxgkrnl, and dxgkrnl has no miniport for the
AGX render node.

## 6. What cannot be tested until the KMD exists

- **Anything that allocates.** `pfnAllocateCb` / `D3DKMTCreateAllocation` route
  to a miniport that does not exist.
- **Anything that submits.** `pfnRenderCb` / `D3DKMTSubmitCommand`, likewise.
- **Present, of any kind.**
- **Whether the runtime accepts our reported caps and feature level.** That is
  Milestone 0's job and it needs a throwaway machine.
- **Adapter binding itself.** Writing `UserModeDriverName` on the live guest is
  forbidden here, and rightly: pointing the live system's D3D runtime at an
  incomplete UMD can take the desktop down.

**The seam is designed so this is a boundary, not a cliff.** Everything above
the D3DKMT/callback line — version negotiation, table shape, format
description, size arithmetic, the DDI contract itself — is either host-tested
in `umd/core` or compile-time asserted against the pinned WDK in `umd/ddi`.
The first thing the miniport unblocks is Milestone 2, and Milestone 1
deliberately sits before it by using the software `D3DKMT` shim that Mesa's
`d3d10umd` target already ships.
