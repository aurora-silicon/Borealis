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

> ### ⚠ SUPERSEDED — see §9
>
> Prior art appeared after this was written (UTM's **Triton**, an MIT D3D11 UMD
> at feature level 11_1). **Objection §1.1(a) below is empirically wrong**, and
> I have my own measurement of why. §1.1(c) survives only in a much reduced
> form. The recommendation is now **Triton + DXVK**, and **D3D10-first is
> obsolete**. §1.1–§1.5 are retained because the *reasoning method* is still
> how the decision should be judged — and because being able to see exactly
> which premise failed is worth more than a clean rewrite.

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

- **If Milestone 0 shows the D3D11 runtime will not negotiate down to the D3D10
  DDI on Windows 11 ARM64**, the D3D10-first plan loses almost all of its
  value — see §1.6, which is now the gating question for the whole programme.
- **If the memory-allocator problem in §1.1(c) turns out to be avoidable**, a
  Vulkan-backed UMD regains most of its appeal. *(Being actively addressed:
  a sibling effort is porting the Honeykrisp winsys onto D3DKMT, which is the
  structural fix rather than a workaround.)*
- **If the `asahi` Gallium driver proves materially less complete than
  Honeykrisp on G14X.** Both share `src/asahi/lib` and the compiler, so this is
  a question about `agx_state.c` coverage specifically.
- **If the concurrent DXVK bring-up reports that DXVK-as-a-runtime already
  works well on this guest**, that does *not* change this decision — it changes
  the priority. DXVK-as-runtime is a different and much cheaper product than a
  UMD, and shipping it is the right way to make DX11 applications run while the
  UMD is built. It is not a substitute (no DWM acceleration, no system-wide
  D3D11, no D3D9/D3D12 on the same adapter).
  *(Now measured by that effort: DXVK 3.0.2 cross-builds for aarch64-windows
  with zero patches, 254/254 targets; its DXGI never consults dxgkrnl to
  enumerate, returning Vulkan physical devices directly, which is exactly why
  app-local DXVK works today and exactly why it can never be a system driver.)*

---

## 1.6 The gating question: will d3d11.dll talk D3D10 DDI on ARM64?

> **ANSWERED — yes.** MEASURED 2026-08-05 against Microsoft's real ARM64
> `d3d11.dll` (Windows 11 25H2, build 26200). The runtime carries a nine-entry
> DDI acceptance table, **four of whose entries are D3D10-family**, emitted by
> live code, and it still resolves the legacy `OpenAdapter10` entry point by
> name. Details and the exact evidence in §1.6.6. **D3D10-first stands.**

The endorsed roadmap is **D3D10 first, then D3D11, then D3D12**. That is a good
plan *if and only if* the system D3D11 runtime will negotiate down to a UMD
that advertises only the D3D10 DDI. If it will not, a D3D10-only driver is
reachable solely through `d3d10.dll`, which essentially nothing uses in 2026 —
and the programme would have to start at D3D11 instead. So this is not one risk
among several; it decides the shape of everything after it.

### 1.6.1 How a UMD is actually selected — MEASURED from the headers

The mechanism is **two separate steps**, and conflating them is what makes this
question look scarier than it is.

**Step 1 — file selection, by *runtime* version.** MEASURED, SDK 26100.6584
`shared/d3dkmthk.h`:

```
:1830-1839  typedef enum _KMTUMDVERSION {
                KMTUMDVERSION_DX9 = 0, KMTUMDVERSION_DX10,
                KMTUMDVERSION_DX11,    KMTUMDVERSION_DX12,
                KMTUMDVERSION_DX12_WSA32, KMTUMDVERSION_DX12_WSA64,
                NUM_KMTUMDVERSIONS } KMTUMDVERSION;
:1841-1845  typedef struct _D3DKMT_UMDFILENAMEINFO {
                KMTUMDVERSION Version;               // In:  UMD version
                WCHAR         UmdFileName[MAX_PATH]; // Out: UMD file name
            } D3DKMT_UMDFILENAMEINFO;
:2364       KMTQAITYPE_UMDRIVERNAME = 1
```

So the runtime asks dxgkrnl, through `D3DKMTQueryAdapterInfo`, *"what file is
the UMD for DX11?"* — an index into the adapter's registration, **not** a
question about DDI capability.

**Step 2 — DDI selection, in user mode, after the DLL is loaded.** The runtime
calls `OpenAdapter10_2`, then `pfnGetSupportedVersions`, and picks from the
list the driver returns. Only here does the D3D10-vs-D3D11 DDI question arise.

The consequence is the useful part: **registering one DLL at both the DX10 and
DX11 indices is a registry question, not a capability question.** Nothing in
the file-selection step can reject a D3D10-only driver, because that step does
not know what DDI the file implements.

> `UserModeDriverName` / `UserModeDriverNameWow` appear **nowhere** in the
> pinned WDK or SDK headers (grep: zero hits across both `Include` trees). They
> are an INF/registry convention consumed by dxgkrnl and documented in the DDI
> reference rather than declared in a header. *(Reasoning from the driver
> model — flagged because it is the one link in this chain not header-cited.)*
> A sibling measurement is worth recording: on the J414s guest,
> `reg query ... /f UserModeDriverName` returns **0 matches**, so the slot this
> driver would fill is genuinely empty today.

### 1.6.2 What the headers say about the D3D10 DDI's status

- **Per-version table widths are explicit.** `d3d10umddi.h:7123-7152`:
  `D3D10DDIARG_CREATEDEVICE`'s function-table member is a union whose arms are
  each annotated *"(Use when Interface == X_DDI_INTERFACE_VERSION)"*. The
  D3D10.0 arm `pDeviceFuncs` is the union's **unconditional base case** — every
  other arm sits behind a `#if D3D1xDDI_MINOR_HEADER_VERSION >= N`.
- **Nothing is deprecated or architecture-gated.** `D3D10_0_DDI_*` at
  `:7685-7690` carries no arch guard, and `D3D10DDI_DEVICEFUNCS` is still a
  live 101-slot struct in the 26100 WDK.

That is real but weak evidence: headers describe the contract, not which code
paths Microsoft compiled into the ARM64 `d3d11.dll`.

### 1.6.3 The strongest existing evidence

**Upstream Mesa tests exactly this configuration, as a maintained test.**
`src/gallium/targets/d3d10umd/tests/tri.cpp:99` loads the D3D10.0-DDI-only UMD
(`SUPPORT_D3D10_1 0`, `SUPPORT_D3D11 0`) and `:120-131` calls

```c
D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_SOFTWARE, hSoftware,
                              Flags, FeatureLevels /* = {10_0}, :95-97 */, ...)
```

wired in as a meson `test()` (`targets/d3d10umd/meson.build:29-39`). So the
D3D11 runtime creating a device on a D3D10.0-DDI-only UMD is a *tested,
maintained* configuration — **on x86 Windows**.

### 1.6.4 What is still genuinely open

1. **Does ARM64 `d3d11.dll` retain the D3D10 negotiation path?** Windows-on-ARM
   only ever shipped with D3D11/12-DDI drivers, so the legacy path could have
   been compiled out. The headers are arch-neutral and say nothing here.
2. **Does the registry/dxgkrnl path behave like the SOFTWARE path?** Mesa's
   evidence comes through `D3D_DRIVER_TYPE_SOFTWARE`, which bypasses dxgkrnl
   entirely — that is precisely why Mesa's target ships its own `D3DKMT*`
   implementations. The hardware path adds the `KMTQAITYPE_UMDRIVERNAME` lookup
   and the question of whether d3d11.dll, having resolved a driver through the
   **DX11** index, will accept a `GetSupportedVersions` list containing no
   `11.*` entry.

(2) is the sharper risk. *(Reasoning, not header-cited:)* historically the
runtime fell back — that is the entire reason `GetSupportedVersions` returns a
*list* — but that fallback was exercised by drivers registered in the DX10 slot.

**Structural mitigation, and it is free:** register the UMD at **both** the DX10
and DX11 indices. `D3D10CreateDevice` then reaches it through the
well-trodden DX10 path, and `D3D11CreateDevice` through DX11 where it may
negotiate down. One registry value converts a single point of failure into two
independent chances.

### 1.6.5 Evidence ladder — what settles it, and what is obtainable offline

| | Check | Settles | Offline? |
| --- | --- | --- | --- |
| **E1** | Static scan of Microsoft's **ARM64 `d3d11.dll`** for the D3D10 `_SUPPORTED` tokens in its version-acceptance table, and for the `GetProcAddress` name strings `OpenAdapter10` / `OpenAdapter10_2` / `OpenAdapter_D3D11On12` | open question (1) | **Yes — but blocked on one artifact we do not have** |
| **E2a** | `aurora-ddiprobe.exe` **Stage A** — drives our UMD's DDI by hand, no D3D runtime involved | that our side of the contract is correct | **Yes, runnable today** |
| **E2b** | `aurora-ddiprobe.exe` **Stage B** — `D3D11CreateDevice(SOFTWARE)` at FL10_0 | open question (1), most of (2) | **Yes, once an image with `d3d11.dll` exists** |
| **E3** | Adapter binding through `UserModeDriverName` on a **throwaway** machine | the remainder of (2) | No |

The D3D10.0 acceptance token to search for in E1 is
`D3D10_0_DDI_SUPPORTED` = `0x000A000100040000`, i.e. the little-endian byte
sequence `00 00 04 00 01 00 0A 00`.

**MEASURED blocker, 2026-08-05:** there is **no Microsoft D3D user-mode runtime
anywhere on this host**. The only Windows image present is
`build/deps/windows-iso/sources/boot.wim` (WinPE ARM64, build 26100), and both
of its images contain `dxgkrnl.sys` but **no** `d3d11.dll`, `dxgi.dll`,
`d3d10*.dll`, `d3d12*.dll` or `dxcore.dll`. Every local `d3d11.dll` is DXVK's
own build, not Microsoft's.

So the shortest path to E1 **and** E2b is the same single artifact: an
`install.wim` / `install.esd` for **26100 ARM64**. `wimlib-imagex` is already
installed on this host, so extraction and — for E2b — augmenting the WinPE
image with `d3d11.dll` + `dxgi.dll` via `wimlib-imagex update` are both
straightforward offline operations. **This is the one thing that unblocks the
gate, and it needs no guest access.**

Until then, **E2a is runnable now**: `aurora-ddiprobe.exe` Stage A imports only
`kernel32` and the UCRT (audited by `build-macos.sh`), so it runs in the WinPE
ARM64 QEMU VM this project already boots for signing.

*(E1 has since been run — see §1.6.6. The blocking artifact was supplied.)*

### 1.6.6 RESULT — the measured answer

**Artifact.** Microsoft `d3d11.dll`, PE32+ Aarch64, 5,024,128 bytes, sha256
`dc97801d879aa22809081375923842c9f9394df5cb81ed2630b9de77c0a24815`, from
`Win11_25H2_English_Arm64_v2.iso`, `sources/install.wim` image 1, extracted with
`wimlib-imagex`.

> **Version skew, stated deliberately.** This driver compiles against **WDK/SDK
> 26100.6584** headers but the runtime measured here is **build 26200** (25H2).
> They do not match, and that is intentional: 26200 is what the J414s guest
> actually runs (10.0.26200.8037), so this is the *target's* runtime rather than
> the SDK's. Newer runtime against older SDK headers is the normal, supported
> direction — the DDI is versioned precisely so that holds — but a reader should
> not assume the two numbers are the same.

Reproduce with `umd/tools/scan-ddi-acceptance.py`.

**Finding 1 — the acceptance table exists and contains D3D10.** At `.rdata`
rva `0x003af700` there is a nine-entry, strictly descending array of `UINT64`
`*_DDI_SUPPORTED` tokens, cleanly delimited (a zero qword at `0x003af6f8`
before it, unrelated data from `0x003af748`):

| rva | token | meaning |
| --- | --- | --- |
| `0x003af700` | `0x000b002200020000` | D3D11 minor 34, build 2 |
| `0x003af708` | `0x000b002000090000` | D3D11 minor 32, build 9 |
| `0x003af710` | `0x000b001000010000` | D3D11 minor 16, build 1 |
| `0x003af718` | `0x000b000f00000000` | **D3D11_1** |
| `0x003af720` | `0x000b000a00020000` | **D3D11_0** |
| `0x003af728` | `0x000a000200010000` | **D3D10_1** |
| `0x003af730` | `0x000a000700000000` | **D3D10_1_x** |
| `0x003af738` | `0x000a000100040000` | **D3D10_0** |
| `0x003af740` | `0x000a000600000000` | **D3D10_0_x** |

The D3D10 tokens are not in a separate legacy blob — they are the tail of the
*same* ordered preference list as the D3D11 ones.

**Finding 2 — the table is live, not orphaned data.** Exactly one ARM64
`ADRP`/`ADD` pair in `.text` takes its address, at rva `0x00167d64`, and the
surrounding code is unmistakable:

```asm
mov  w8, #0x9              ; count = 9
str  w8, [x1]              ; *puEntries = 9
cbz  x2, done              ; if (buffer == NULL) return
adrp x8, 0x1803af000
add  x8, x8, #0x700        ; x8 = &table
ldp  q6, q7, [x8]          ; copy 72 bytes = 9 * sizeof(UINT64)
stp  q6, q7, [x2]
ldp  q6, q7, [x8, #0x20]
stp  q6, q7, [x2, #0x20]
ldr  x8, [x8, #0x40]
str  x8, [x2, #0x40]
mov  w0, #0                ; S_OK
ret
```

That is the `pfnGetSupportedVersions` two-call protocol — count first, then the
buffer — implemented on the runtime's side over this exact table.

**Finding 3 — the legacy entry point is still resolved by name.** Both
`OpenAdapter10_2` (rva `0x003b08b0`) and, as a *separate* NUL-terminated
string, `OpenAdapter10` (rva `0x003b08c0`) are present in `.rdata`, alongside
`OpenAdapter_D3D11On12`. A runtime that only ever called `OpenAdapter10_2` would
have no reason to carry the bare name.

**Finding 4 — there is only one negotiator, and it is `d3d11.dll`.** MEASURED
imports: `d3d10.dll` and `d3d10_1.dll` both **statically import `d3d11.dll`**,
and `d3d10core.dll` contains **no** acceptance tokens at all. So the D3D10 API
surface is implemented on top of the D3D11 runtime; both the DX10 and DX11
registration indices lead to the same negotiation code and the same table.
This is what makes the two-index registration trick coherent rather than
merely harmless.

**What this does and does not prove.**

- **Proved:** the ARM64 D3D11 runtime on the target's own build understands the
  D3D10 DDI, and the exact token this driver emits for D3D10.0 —
  `0x000A000100040000`, build version and all — is in its accepted set.
  `umd/tests/AuroraUmdDdiTests.c` pins the whole table so a future
  re-measurement that disagrees fails a test instead of silently changing an
  assumption.
- **Not proved:** that the *adapter-binding* path (INF → `UserModeDriverName` →
  dxgkrnl → `KMTQAITYPE_UMDRIVERNAME` → LoadLibrary) routes a D3D10-only driver
  into that code. That is E3, it needs a throwaway machine, and it is the real
  residual risk. Stage B of `aurora-ddiprobe.exe` narrows it further but cannot
  close it, because `D3D_DRIVER_TYPE_SOFTWARE` bypasses dxgkrnl by design.

**Three of the versions this driver advertises are not equally useful.**
MEASURED against the table above: `D3D10_0` and `D3D10_0_x` are accepted;
**`D3D10_0_7` is not in the runtime's table**, so it can never be selected on
this build. The same applies to `D3D11_0_7` on the future D3D11 rung — only
`D3D11_0` (minor 10) is listed. `core/aurora_umd_ddi.c` now records this per
entry and the host tests assert that at least one advertised interface is
reachable; the unreachable ones are kept advertised because other Windows
builds carry different tables.

### 1.6.7 Stage B feasibility in the WinPE QEMU VM — MEASURED, and it is viable

Checked rather than assumed, because it decides whether the live confirmation
is cheap or a project:

- `d3d11.dll`'s **static** import closure is 34 api-sets plus `dxgi.dll`,
  `KERNELBASE.dll`, `msvcp_win.dll`, `ntdll.dll` and `win32u.dll`. **Every one
  of those except `dxgi.dll` is already present in the WinPE ARM64 image**
  (verified with `wimlib-imagex` against `boot.wim` image 2), and `dxgi.dll` is
  extracted alongside `d3d11.dll`.
- The heavyweight dependencies that are *absent* from WinPE — `dxcore.dll`,
  `d3d11on12.dll`, `D3DSCache.dll`, `dcomp.dll` — are all **delay-loaded**, so
  they are only needed if those code paths actually run.
- `qemu-system-aarch64` and the `edk2-aarch64-code.fd` firmware this project
  already uses are present; the ADK (`winpe.wim`, `WinPE_OCs`) is **not**, but
  it is not needed — that is only used for adding PowerShell packages, and the
  probe needs none.

**Recipe** (not yet executed): inject `d3d11.dll`, `dxgi.dll`,
`AuroraD3D11.dll` and `aurora-ddiprobe.exe` into `boot.wim` image 2, point
`winpeshl.ini` at the probe, rebuild the boot ISO with `xorriso`, boot under
QEMU with a raw result drive, and read the marker
`AURORA_DDIPROBE_PASS` / `_FAIL` back off it. The residual risk is that
`D3D11CreateDevice` touches the delay-loaded `dxcore.dll` during adapter
enumeration; if so, that one file is the only addition needed.

## 2. The KMD dependency, scoped

> **Ownership note.** The miniport is now being built as a separate effort in
> `drivers/AppleAgxWddm/`, and a sibling effort is porting the Honeykrisp
> winsys onto D3DKMT — which is the structural fix for the two-allocator
> problem in §1.1(c). This section is retained because it is the analysis that
> motivated both; §2.6 states what this tree needs from that contract.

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

### 2.6 What this tree needs from the miniport contract — **ANSWERED**

The miniport effort has published `drivers/AppleAgxWddm/CONTRACT.md`, with
`drivers/AppleAgxWddm/core/agxw_contract.h` as the WDK-free machine-readable
form. Every item below is answered there (§12), and the three that gate the
most design came back the way this tree needed:

| # | Need | Answer |
| --- | --- | --- |
| 1 | private-data size | **Pinned and `_Static_assert`ed on both sides.** `AGXW_RESOURCE_PRIVATE_SIZE` = 16, `AGXW_ALLOC_PRIVATE_SIZE` = 32. A drift is a build failure, not pool corruption. |
| 2 | when a GPU VA is valid | **Record time. No patch time, no allocation list.** Addresses can be baked into command buffers as recorded. |
| 3 | CPU-visible segment | **Yes** — `pfnResourceMap` returns a direct pointer; no staging copy. |
| 4 | escape ABI | Two versioned escapes only (`GET_PARAMS`, `GET_TIME`). |
| 5 | context/engine | One `D3DKMTCreateDevice` per VM, `CreateContextVirtual` per queue, 1 node, 3D+compute. |
| 6 | fences | Monitored fences with `FenceValueCPUVirtualAddress` — lock-free CPU-side reads. |
| 7 | one allocator | **Structural, not conventional:** both this UMD and the Vulkan winsys land on the same `DxgkDdiCreateAllocation`, with the falsifiable acceptance test that *nothing calls `GEM_CREATE`*. This closes the two-allocator objection in §1.1(c). |

**Consequences for this tree**, to act on when the resource layer is written:

- `pfnCalcPrivateResourceSize` returns `AGXW_RESOURCE_PRIVATE_SIZE` from the
  shared header — **link `agxw_contract.h`, do not transcribe the constant**.
  `umd/core/aurora_umd_objsize.h` keeps its overflow-checked arithmetic for the
  driver's *own* object headers, which remain Aurora's problem.
- Record-time VAs plus no patch locations means the command-buffer design can
  be the simple one. Per the miniport's own top overturn risk —
  `ReserveGpuVirtualAddress` possibly not honouring `BaseAddress` — address
  handling here will stay behind a single accessor so that a change in how VAs
  arrive does not spread through the resource layer.
- A CPU-visible segment removes the staging path from `pfnResourceMap`
  entirely, which is a large simplification of the map/unmap entries.
- Registration at both the DX10 and DX11 indices is adopted by the INF and
  pinned as `AGXW_UMD_REGISTERED_INDEX_MASK`. §1.6.6 finding 4 is the
  measurement that makes it coherent: `d3d10.dll` and `d3d10_1.dll` both
  statically import `d3d11.dll`, so **both indices lead to the same negotiator
  and the same acceptance table**.

The original list, retained for provenance — listed in the order the UMD hits
them, with why each matters *here* rather than in the abstract:

1. **Per-allocation private-data size and layout.** `pfnCalcPrivateResourceSize`
   must return a byte count before the resource exists, and the runtime does not
   re-check it (see `umd/core/aurora_umd_objsize.h` for why that is a memory-
   safety property, not a nicety). We need the miniport's private blob size to
   be either fixed or a documented function of the resource descriptor.
2. **When a GPU virtual address becomes valid** — at `DxgkDdiCreateAllocation`
   or at `DxgkDdiBuildPagingBuffer`/map time. This decides whether the UMD can
   bake addresses into command buffers at record time or must defer to patch
   time, which is a different command-buffer design, not a flag.
3. **`DXGK_QUERYSEGMENTOUT` shape** — how many segments, aperture vs memory,
   and specifically **whether any segment is CPU-visible**. That single bit
   decides whether `pfnResourceMap` can hand back a direct pointer or has to
   stage through a copy, which is most of the resource layer's design.
4. **The escape ABI** (`D3DKMTEscape` / `DxgkDdiEscape`), including its
   versioning discipline. This is the pressure valve for everything WDDM does
   not model, and the UMD will need it early for AGX identity and `GET_PARAMS`
   before proper caps plumbing exists. Getting a versioned envelope agreed at
   the start is much cheaper than retrofitting one.
5. **Context/engine model** — node and engine counts, and whether the UMD
   builds hardware commands directly or hands `DxgkDdiRender` an intermediate
   buffer to translate.
6. **Fence semantics** — monitored fence versus legacy sync object, and whether
   a CPU-side wait costs a kernel round trip. This determines the shape of
   `pfnFlush` and of query readback.
7. **Whether the miniport calls AGXKMD through an internal kernel entry point
   or duplicates it.** This matters beyond the miniport: if the D3DKMT winsys
   effort and the miniport end up on *different* allocators, §1.1(c) reappears
   one layer down. They should bottom out in the same allocator.

One request that cuts across both sibling efforts: whatever `agx_device`
becomes on D3DKMT should not be Honeykrisp-specific. The `asahi` Gallium driver
this roadmap depends on shares `src/asahi/lib` with Honeykrisp, so a winsys
interface shaped only around Vulkan's needs would have to be reworked at
Milestone 3.

---

## 3. Staged plan — D3D10 first, then D3D11, then D3D12

Sequenced to the endorsed roadmap. Each milestone names its own verification.

### Milestone 0 — the gate: will d3d11.dll negotiate down? **(do this first)**

Everything after this is shaped by the answer (§1.6). Three sub-steps, ordered
by what is obtainable today:

| | Step | Status |
| --- | --- | --- |
| **0a** | Run `aurora-ddiprobe.exe` Stage A in the WinPE ARM64 QEMU VM. Proves the driver's own DDI contract: `OpenAdapter10_2` → `GetSupportedVersions` → `CalcPrivateDeviceSize` → `CreateDevice`, every table slot written, traps reporting `E_NOTIMPL` through `pfnSetErrorCb`. | **Built and audited; not yet run.** Needs no new artifact. |
| **0b** | Obtain an `install.wim`/`install.esd` for 26100 ARM64; extract Microsoft's `d3d11.dll`; scan for the D3D10 `_SUPPORTED` tokens and the `OpenAdapter10*` name strings (E1). | Blocked on that one file. Offline once it exists. |
| **0c** | Add `d3d11.dll` + `dxgi.dll` to the WinPE image with `wimlib-imagex update`, then run Stage B — `D3D11CreateDevice(SOFTWARE)` at FL10_0 (E2b). | Same file unblocks it. |

**Observable value:** 0a is a genuine pass/fail on our own driver today; 0b/0c
answer the programme's gating question without ever touching the target.

**If 0b/0c say no**, the plan changes shape immediately: skip D3D10 as a
shipping target, keep it only as an internal bring-up path, and make the D3D11
DDI (Milestone 4 below) the first shipping rung.

### Milestone 1 — software D3D10 device, no KMD

Compose Mesa's `d3d10umd` + `llvmpipe` with this tree's ARM64 build recipe and
the target's own software `D3DKMT` shim. A D3D10 device that clears and draws,
entirely in software, on Windows ARM64.

- **Verified by:** Mesa's `targets/d3d10umd/tests/tri.cpp`; then
  `gpu/dxvk-port/samples/d3d11-triangle.cpp` for the D3D11-runtime path.
- **Value:** proves the whole DDI plumbing with zero hardware risk, and
  establishes the seam the KMD later replaces. Note `llvmpipe` needs an AArch64
  LLVM cross-build — nobody upstream has built this target for aarch64.

### Milestone 2 — WDDM render miniport (shim over AGXKMD)

*Owned by the sibling miniport effort; this tree consumes its contract.*
`D3DKMTCreateDevice` / `CreateAllocation` / `SubmitCommand` reach real AGX
memory.

- **Verified by:** a D3DKMT-only probe — allocate, map, submit an empty command
  buffer, wait a fence — the direct analogue of
  `drivers/AppleAgxGpu/tools/agx-hardware-probe.c` one layer up.
- **Also gated on** `AppleAgxGpu` proving `GET_PARAMS` and firmware boot on real
  hardware (`drivers/AppleAgxGpu/README.md:210-212`).

### Milestone 3 — FL10_0 on hardware **(the D3D10 deliverable)**

Swap `llvmpipe` for the `asahi` Gallium driver; swap the software `D3DKMT` for
the real one. DXBC → TGSI → `tgsi_to_nir` → AGX. First triangle from the GPU.

- **Verified by:** the triangle sample plus golden-image comparison in the style
  of `gpu/dxil-corpus/golden/`.
- **What FL10_0 actually buys** — and this is entirely contingent on Milestone
  0: D3D10-era titles natively; D3D11 applications that accept a 10_0 device
  *if* the runtime negotiates down; and, most importantly, a plausible route to
  getting DWM off WARP, since DWM composes through the D3D11 runtime. If
  Milestone 0 said no, FL10_0 buys only `d3d10.dll` clients — close to nothing.

### Milestone 4 — the D3D11 DDI

Two independent bodies of work, and they can proceed in parallel:

1. **The 150-entry `D3D11DDI_DEVICEFUNCS` table.** *Skeleton already written in
   this directory* — generated from the pinned WDK header, every slot filled,
   traps in place, compiled and size-asserted. What remains is replacing traps
   with implementations. This work had to happen under either candidate base
   (§1.2), which is why it was done first rather than last.
2. **A D3D11-capable Gallium frontend.** Mesa's `d3d10umd` stops at D3D10.0;
   compute, UAVs, tessellation and deferred contexts have no counterpart there.
   Enabling `SUPPORT_D3D10_1` first is the cheap half-step.

- **Verified by:** the signed DXIL/DXBC corpus already pinned in
  `gpu/dxil-corpus/` and its exact-value oracles.

### Milestone 5 — SM5 shaders via `dxbc-spirv`

`DXBC → dxbc-spirv → SPIR-V → spirv_to_nir → NIR → asahi`. Reaches compute and
tessellation without writing a DXBC decoder, and sidesteps TGSI's inability to
express compute on `asahi` (`agx_state.c:1980`). Feature level 11_0.

### Milestone 6 — DWM off WARP

Present path, cross-adapter resources with `AppleDisplay`, real paging.

### Milestone 7 — D3D12

**A different DDI, not an extension of this one.** MEASURED: `d3d12umddi.h` is
19,031 lines against `d3d10umddi.h`'s 8,344, with **45** versioned
`D3D12DDI_DEVICE_FUNCS*` tables and its own `PFND3D12DDI_OPENADAPTER`
(`:2694`). The runtime contract is explicit — command lists, pipeline state
objects, descriptor heaps, residency budgets — none of which Gallium models,
because Gallium is an implicit-state API.

**This is the one rung where the backend choice should be re-opened rather than
inherited.** vkd3d-proton, already ported in `gpu/vkd3d-port/`, is built around
exactly D3D12's explicit model; the honest expectation is that D3D12 wants a
different backend from D3D10/11, and that §1.1(c)'s allocator problem must be
solved by then anyway.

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
├── probe/aurora_ddiprobe.c      Milestone 0 harness (see §1.6.5)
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

- **The DXGI DDI table is version-widened too**, and this caught a real bug in
  the first draft of this driver:

  | Struct | bytes | pointers |
  | --- | --- | --- |
  | `DXGI_DDI_BASE_FUNCTIONS` (DXGI 1.0) | 56 | **7** |
  | `DXGI1_1_DDI_BASE_FUNCTIONS` | 64 | 8 |
  | `DXGI1_2_DDI_BASE_FUNCTIONS` | 120 | 15 |

  A D3D10.0 device is handed the **seven**-entry table, so writing
  `pfnResolveSharedResource` — the eighth — runs one pointer past the runtime's
  allocation. `ddi/aurora_dxgi.c` now fills seven and extends only when the
  negotiated version guarantees more. Mesa's `d3d10umd` fills exactly those
  seven and never touches the eighth, which corroborates the reading.

- **WinPE ARM64 has no D3D user-mode runtime at all.** MEASURED with
  `wimlib-imagex` against `build/deps/windows-iso/sources/boot.wim` (build
  26100): both images contain `Windows/System32/drivers/dxgkrnl.sys` but
  **no** `d3d11.dll`, `dxgi.dll`, `d3d10*.dll`, `d3d12*.dll` or `dxcore.dll`.
  This is why `aurora-ddiprobe.exe` is split into two stages and why
  `build-macos.sh` fails the build if Stage A ever acquires a static import of
  the D3D runtime.

### 4.3 Build and test

```console
umd/build-macos.sh          # -> build/aurora-umd/{AuroraD3D11.dll,aurora-ddiprobe.exe}
sh umd/tests/run-host-tests.sh
```

Current status, all MEASURED on this host:

- `build-macos.sh` produces `IMAGE_FILE_MACHINE_ARM64` + `IMAGE_FILE_DLL`,
  exporting exactly `OpenAdapter10` and `OpenAdapter10_2`, importing only
  `KERNEL32.dll` and the UCRT `api-ms-win-crt-*` set.
- It also produces `aurora-ddiprobe.exe` (ARM64), and **fails the build** if
  that probe ever acquires a static import of `d3d11`/`dxgi`/`d3d10` — Stage A
  must stay runnable where no D3D runtime exists.
- `run-host-tests.sh` passes 15 suites, then re-runs all of them under
  ASan/UBSan, then verifies the generated device-function tables are not stale.

Neither binary has been executed. `aurora-ddiprobe.exe` is the thing that will
execute them (§1.6.5, Milestone 0a).

---

## 5. What is implemented, and what is a stub

**Advertised DDI: D3D10.0 only**, matching the roadmap and matching what the
planned Mesa backend can actually serve. `AURORA_UMD_DDI_ADVERTISE_D3D10_1` and
`…_D3D11` exist and default to off; the host tests assert that default, so
turning a rung on is deliberate rather than accidental.

**Implemented and real:**

- `OpenAdapter10`, `OpenAdapter10_2`, `pfnGetSupportedVersions`, `pfnGetCaps`,
  `pfnCloseAdapter`.
- `pfnCalcPrivateDeviceSize`, `pfnCreateDevice`, `pfnDestroyDevice`,
  `pfnRelocateDeviceFuncs` (one per table width — the D3D10 and D3D11 variants
  take different pointer types and are not interchangeable).
- `pfnCheckFormatSupport`, `pfnCheckMultisampleQualityLevels`,
  `pfnCheckCounterInfo`, `pfnCheckCounter`, `pfnSetTextFilterSize`.
- The DXGI DDI base functions — as *honest refusals*, not as no-ops, and
  width-correct for the negotiated version.

**Both device tables are generated and compiled in every build** — 101 slots for
D3D10, 150 for D3D11 — so the D3D11 rung is a switch plus the work behind it,
not a new body of code.

**Stubbed, and deliberately so:** the remaining 94 D3D10 entries (and 143 D3D11
entries) — every draw, resource, view, shader, sampler, query and map entry
point. Each holds a typed trap that reports `E_NOTIMPL` through the runtime's
`pfnSetErrorCb`. A driver that returned silently would produce corrupt
rendering; a driver with `NULL` entries would fault inside the application.
Refusing loudly is the only correct third option, and
`aurora-ddiprobe.exe` Stage A asserts that it happens.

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


---

## 7. The D3D10 artifact — build spec for the Mesa port

The shipped D3D10 driver is **Mesa's `d3d10umd` frontend over the `asahi`
Gallium driver**, cross-built for aarch64-windows. That build lives in `gpu/`
and is owned by the Mesa-port effort; this section is the spec, verified
against the real Mesa tree so it is not guesswork. What `umd/` contributes to
the D3D10 artifact is the registration and packaging layer (§8) — not the DLL.

### 7.1 Build inputs

| Input | Value |
| --- | --- |
| Mesa pin | `47c7d2f27d3718c43a4c8acee63d6883ecb0fe01` (same pin as `gpu/honeykrisp-port/build-windows.sh:8`) |
| Toolchain | llvm-mingw 20260616, `aarch64-w64-mingw32-clang` |
| Cross file | the shape of `gpu/honeykrisp-port/cross-aarch64-windows.txt` |
| meson options | `-Dgallium-d3d10umd=true` (`meson.options:132-137`), `-Dgallium-drivers=asahi`, `-Dgallium-d3d10-dll-name=AuroraD3D11` |

**The DLL name is a hard coordination point.** `gallium-d3d10-dll-name`
defaults to `libgallium_d3d10` (`meson.options:163-169`). It must be set to
match the name registered in the INF and copied by `CopyFiles`, or step 1 of
UMD loading resolves a file that is not in the driver store. `AuroraD3D11` is
the name already in `AppleAgxWddm.inx`; one DLL serves D3D10 now and D3D11
later, so the name is version-neutral on purpose.

### 7.2 Header staging — already solved here, reuse it

`d3d10umd` needs the WDK/SDK DDI headers that mingw does not ship. The recipe
is in `umd/build-macos.sh` and is MEASURED working; three findings will
otherwise cost the port a day each:

- Stage exactly: `d3d10umddi.h`, `d3dumddi.h`, `d3dkmddi.h`, `d3dkmthk.h`,
  `d3dkmdt.h`, `d3dukmdt.h`, `dxgiddi.h`, `dxmini.h`, and the three
  `d3d1xTokenizedProgramFormat.hpp`. Mesa's own
  `src/gallium/targets/d3d10umd/README.md` lists the same set, and
  `include/winddk/README.txt` is where Mesa expects them.
- **Do not** stage `winapifamily.h` or `d3d9types.h` — mingw has its own, and
  the SDK's `winapifamily.h` pulls `winpackagefamily.h`, which mingw lacks.
- **Do not** define `WIN32_LEAN_AND_MEAN` — 20 `unknown type name 'NTSTATUS'`
  errors out of `d3dkmddi.h:1297` onwards.

### 7.3 The one piece of new code: the screen seam

`d3d10umd` reaches its driver through a single extern:

```c
EXTERN_C struct pipe_screen *d3d10_create_screen(void);   /* Adapter.cpp:42 */
```

The existing implementation (`targets/d3d10umd/d3d10_gdi.c`, 99 lines) is
hardwired to software: it builds a GDI `sw_winsys` and calls
`llvmpipe_create_screen()` / `softpipe_create_screen()`. **This is the entire
integration point** — an asahi variant calls `agx_screen_create()` instead:

```c
struct pipe_screen *agx_screen_create(int fd, struct renderonly *ro,
                                      const struct pipe_screen_config *config);
                                      /* drivers/asahi/agx_public.h */
```

Two things to resolve, both real:

1. **`agx_screen_create` takes an `int fd`.** There is no fd on Windows. How
   the device is opened is whatever the D3DKMT winsys port established; the
   seam must use that, not invent a second open path. This is the concrete
   place the "one allocator" property is either preserved or lost.
2. **`with_gallium_asahi` pulls in `winsys/asahi/drm`** (`src/gallium/meson.build:73-78`)
   — the Linux DRM winsys. The Windows build must select the D3DKMT winsys
   instead, which is a meson change, not a source change.

### 7.4 `dxbc-spirv` — **defer it; D3D10 cannot exercise it**

The instruction was to wire `dxbc-spirv` in now. Recommending against it, on
evidence:

- **The D3D10 DDI has no compute.** `D3D10DDI_DEVICEFUNCS` has no
  `pfnDispatch`, no `pfnCreateComputeShader`, no UAV entries — those are D3D11
  additions (`d3d10umddi.h:2540-2554`). CS 4.0 on 10.x hardware is exposed
  through the *D3D11* runtime and requires the D3D11 DDI.
- The TGSI limitation I raised — `agx_state.c:1980`,
  `assert(cso->ir_type == PIPE_SHADER_IR_NIR && "TGSI kernels unsupported")` —
  applies **only to compute kernels**. Graphics stages go through
  `tgsi_to_nir()` at `agx_state.c:1876-1878` and work.

So for the D3D10 rung the existing DXBC→TGSI path is sufficient, and
`dxbc-spirv` would be code the rung cannot execute. It becomes necessary at the
D3D11 rung, exactly when compute appears. **The door stays open cheaply**: the
shader seam in `d3d10umd` is `Shader.cpp`/`ShaderTGSI.c` behind
`CreateVertexShader`/`CreatePixelShader`, so adding a second lowering path
later does not disturb the D3D10 one.

### 7.5 What cannot be tested yet, and why that is fine

The miniport's `StartDevice` returns `STATUS_NOT_IMPLEMENTED`, so no adapter
exists and the DLL cannot be loaded end-to-end. That does not block this build:
the artifact is buildable, auditable and packageable now, and Milestone 1 of
§3 deliberately sits before the KMD by using `llvmpipe` and the software
`D3DKMT` shim that `d3d10umd`'s target already ships. Building the software
configuration first also isolates a Mesa-port failure from a miniport failure,
which is worth the extra configuration.

---

## 8. Registration and packaging — owned here

A UMD is not a device and has no INF of its own; it is registered by the
*adapter's* INF. `umd/inf/aurora-umd-registration.inc` holds that fragment, and
`umd/tools/validate-umd-registration.py` checks any INF against it.

**The trap this exists for.** `UserModeDriverName` is `REG_MULTI_SZ` and the
*position* of each string is the `KMTUMDVERSION` index. `REG_MULTI_SZ` is
terminated by an *empty* string — so an empty entry does not skip an index, it
**terminates the whole value**. This form:

```ini
HKR,, UserModeDriverName, %REG_MULTI_SZ%, "", "X.dll", "X.dll"
```

registers **nothing at all**, and the only symptom is an adapter that never
binds a UMD: no error, and the value looks correct in regedit. Every slot up to
the highest registered index must hold a non-empty name.

`umd/core/aurora_umd_registration.c` builds and validates the payload, and is
host-tested precisely because the failure is unobservable short of a machine
that will not bind. The tests also pin `AURORA_UMD_REGISTERED_INDEX_MASK ==
0x6` against the miniport's `AGXW_UMD_REGISTERED_INDEX_MASK`, so the two
drivers cannot drift apart silently.

`run-host-tests.sh` additionally runs the validator over the shipping miniport
INF as an **advisory** check — it is not this tree's file, so a failure there is
reported rather than fatal.


---

## 9. Re-evaluation: Triton changes the answer

Prior art: **UTM v5.0.4 (2026-08-01)** ships D3D11 for Windows 11 ARM64 guests —
a BSD-3-Clause WDDM render miniport (9,055 lines, ARM64 in production) and
**Triton**, an **MIT D3D11 UMD implementing the Microsoft DDI at feature level
11_1** (9,589 lines, of which ~100 touch its virtio transport).

Triton is architecturally *exactly* what §1.1 dismissed: it converts D3D11 DDI
calls back into D3D11 **API** calls, so what sits behind it is an ordinary
`ID3D11Device`. On Linux hosts their chain is `DDI → Triton → D3D11 API → DXVK
→ Vulkan`.

**I could not read the Triton source — it is not on this host.** So rather than
accept or reject the claim on assertion, I tested the *premise my objection
rested on*, using headers I do have.

### 9.1 Objection (a) is wrong, and here is my own evidence

§1.1(a) argued the reuse was illusory because the DDI and the API encode
different semantics, so a bridge would approach the size of DXVK's 32,325-line
`src/d3d11`. That was reasoning about the shape of the problem without
measuring it.

MEASURED, comparing `D3D11DDI_DEVICEFUNCS` (152 entries, WDK 26100.6584)
against `ID3D11Device`/`ID3D11DeviceContext` methods: 44% match by *exact name*
alone. The residue is not semantic distance — it is naming and specialisation:

| DDI entries | Relationship to the API |
| --- | --- |
| `DynamicIABufferMapNoOverwrite`, `DynamicConstantBufferMapDiscard`, `StagingResourceMap`, `DynamicResourceMapDiscard`, … | all one API `Map` with a different `D3D11_MAP` flag — the DDI pre-splits the hot path |
| `SetRenderTargets`, `SetBlendState`, `SetDepthStencilState`, `SetRasterizerState` | `OMSetRenderTargets`, `OMSetBlendState`, `OMSetDepthStencilState`, `RSSetState` — prefix only |
| `IaSetTopology`, `QueryEnd`, `DefaultConstantBufferUpdateSubresourceUP` | `IASetPrimitiveTopology`, `End`, `UpdateSubresource` |
| `ShaderResourceViewReadAfterWriteHazard`, `ResourceReadAfterWriteHazard` | **no API analogue** — hazard hints; a bridge makes them no-ops, since the backend tracks its own hazards |
| `CalcPrivateXSize` / `CreateX` pairs | the API's single `CreateX`, with the DDI splitting sizing from construction |

So the D3D11 DDI is a *lowered, performance-specialised form of the D3D11 API*,
not a different model. A near-mechanical bridge over ~150 mostly-one-line
entries plus object lifetime bookkeeping landing near 10,000 lines is entirely
credible. **9,589 lines is the right order of magnitude, and my objection was
not.**

Objection (b) — "presentation is new code either way" — was true and is simply
answered by someone having written it: `tritonDxgi.c` is a full DXGI DDI, MIT.

### 9.2 Objection (c) survives, but only as one named gap

§1.1(c) — two allocators for one GPU — was the strongest objection and drove
the whole sequencing. Its original form is **dissolved**: the D3DKMT winsys port
means Honeykrisp allocates through `D3DKMTCreateAllocation` → dxgkrnl →
`AppleAgxWddm`, the same allocator the D3D runtime uses.

What remains is the same problem one level up, and it is much smaller. The D3D
runtime needs a **D3DKMT allocation handle** for anything it presents or shares.
In this chain the memory is allocated by Honeykrisp behind Vulkan, so something
must bridge "VkImage" to "D3DKMT handle". MEASURED, both sides:

- **DXVK is already ready.** `src/d3d11/d3d11_features.cpp:294-295` queries
  `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT` and `…OPAQUE_WIN32_BIT`
  for its shared-resource tiers, and `d3d11_device.cpp:1486` uses the matching
  semaphore type. DXVK *expects* the Vulkan driver to speak Win32 external
  memory.
- **Honeykrisp does not.** `src/asahi/vulkan/hk_physical_device.c:68-73,164`
  advertises `KHR_external_memory`, `KHR_external_memory_fd`,
  `EXT_external_memory_dma_buf`, `KHR_external_fence_fd`,
  `KHR_external_semaphore_fd` — every handle type is **Linux**. There is no
  `KHR_external_memory_win32`, `_semaphore_win32` or `_fence_win32`.

That is the whole gap: **three Win32 handle-type backends in one driver.** The
handle-type-agnostic `KHR_external_memory` plumbing is already present, and
`OPAQUE_WIN32_KMT` *is* the D3DKMT global-handle type — which, post-winsys-port,
Honeykrisp's allocations already are. This is plumbing, not architecture:
weeks, and it belongs to whoever owns the Honeykrisp port.

**It is not optional.** Without it there is no present path and no shared
resources, so it should be scheduled as a first-class item rather than
discovered during integration.

### 9.3 D3D10-first is obsolete — and my own M0 finding is why

The case for D3D10-first was that D3D11 meant writing 150 DDI entries from
scratch, so a lower rung would produce something working sooner. If a D3D11 UMD
at FL11_1 is largely vendorable, that argument collapses in the good direction.

**It collapses harder than that, on evidence already in this document.**
§1.6.6 finding 4: `d3d10.dll` and `d3d10_1.dll` both *statically import*
`d3d11.dll`, and `d3d10core.dll` carries no DDI acceptance tokens at all. There
is exactly one negotiator. Therefore:

| Base | Serves D3D10 clients | Serves D3D11 clients |
| --- | --- | --- |
| **D3D11 UMD** | yes — via `d3d10.dll` → `d3d11.dll`, at full feature level | yes, FL11_1 |
| D3D10 UMD | yes, FL10_0 | yes, but only FL10_0 |

**A D3D11 UMD strictly dominates.** D3D10 support is not a rung to build; it is
something a D3D11 UMD gets for free through a runtime that is already there.

**This reverses advice the user acted on, so it should be said plainly:
D3D10-first was the right call given what was known, and it is the wrong call
now.** The thing that changed is not opinion — it is that a permissively
licensed D3D11 UMD turned out to exist.

### 9.4 The effort estimate, checked rather than adopted

2–5 months (from 6–18) is **plausible for the vendoring and build**, with two
qualifications that should travel with the number:

- It **excludes §9.2's Win32 external-memory work**, which is unscheduled and
  is a hard prerequisite for present.
- It is **gated on the miniport**, whose `StartDevice` still returns
  `STATUS_NOT_IMPLEMENTED`. Nothing loads end-to-end until that lands.

The favourable factors are real: every layer exists, all permissively licensed;
DXVK 3.0.2 cross-builds for aarch64 with zero patches; and Triton is ~99%
transport-independent behind a deliberate bridge, which is the difference
between vendoring and porting. The unfavourable one is that **nobody has run
any of it against a real GPU driver rather than a virtio one**, and the
`OPAQUE_WIN32_KMT` gap is the first evidence that "transport-independent" and
"backend-independent" are not the same claim.

### 9.5 What stands unchanged

- **The M0 result** (§1.6.6): ARM64 `d3d11.dll` retains the D3D10 DDI, the
  nine-entry acceptance table, `OpenAdapter10` still resolved by name. Now more
  useful, not less — it is what proves a D3D11 UMD serves D3D10 clients too.
- **Two-index registration** (§8) and the `UserModeDriverName` truncation bug.
- **The 150-entry generated table and typed traps.** Under Triton these become
  a cross-check rather than the implementation: the table is generated from the
  pinned WDK, so it can verify a vendored UMD fills every slot the *pinned*
  header declares. Vendored code is compiled against whatever headers its
  author used.
- **The accessor discipline** for adapter shape and GPU VAs.

### 9.6 The four-binary ARM64 package — a bug this exposed in my own work

A native ARM64 UMD **cannot be loaded into an emulated process**, so one binary
cannot serve every client. Windows on ARM64 resolves `UserModeDriverName` to the
native/ARM64X image (serving ARM64 and, through the forwarder, the ARM64EC
processes that x64 applications run as) and `UserModeDriverNameWow` to a
32-bit **x86 PE32** image. A shipping package is four binaries: ARM64X
forwarder, arm64, arm64ec, x86.

**My INF fragment named the same DLL in both values** — which would leave every
x86 application unable to load a UMD. Fixed: the fragment now carries separate
`%AURORA_UMD_DLL%` and `%AURORA_UMD_DLL_WOW%` tokens, and
`validate-umd-registration.py --driver-wow` rejects an INF that names one file
in both. A host test asserts the rejection fires.

The same issue is currently live in `drivers/AppleAgxWddm/AppleAgxWddm.inx:115`
(the earlier empty-entry truncation there has since been fixed). The advisory
check in `run-host-tests.sh` reports it.

### 9.7 The Gallium port cost — measured, and it settles it

Task #13 tried to build the Mesa route. `src/gallium/drivers/asahi` **has never
been built for Windows**, and the measurement is not close:

| | |
| --- | --- |
| driver size | 13,238 lines |
| lines in files that `#include <xf86drm.h>` | **4,977** |
| libdrm call sites | 25 |
| existing `_WIN32` conditioning | **none** |
| first build result | `agx_state.h:9:10: fatal error: 'xf86drm.h' file not found` |

Worse than the raw count: `agx_batch.c` builds `struct drm_asahi_submit` and
issues `DRM_IOCTL_ASAHI_SUBMIT` **directly**, bypassing the `agx_device_ops_t`
seam the Windows winsys implements — the same defect Honeykrisp needed patch
0006 to fix for Vulkan. So the seam that was supposed to make this portable is
not used by the code that most needs it.

Assessed as a patch series of the order of Honeykrisp's 0004–0014: the whole
Windows port, again, for the Gallium driver.

**Put beside §9.1–9.2, this is decisive.** The two facts arrived independently
and point the same way:

| | Mesa `d3d10umd` + `asahi` | Triton + DXVK |
| --- | --- | --- |
| new porting at the backend layer | ~13k-line Gallium driver, no `_WIN32` anywhere | **none** — DXVK 3.0.2 cross-builds for aarch64 with zero patches, 254/254 targets |
| UMD layer | frontend exists, D3D10-only | 9,589 MIT lines, FL11_1, ~99% transport-independent |
| known remaining gap | the Gallium port, *plus* §9.2 | §9.2 only |

Both routes need the Win32 external-memory work in §9.2. Only one of them also
needs a Gallium port. Also measured: **llvmpipe is impossible on this target**
— there is no LLVM for `aarch64-w64-mingw32` — so the software fallback that
Milestone 1 leaned on is softpipe, which narrows the Mesa route's value as a
bring-up path too.

### 9.8 The failure mode this must never have — now a build gate

Task #13's first asahi build **exited 0 and produced a DLL whose manifest read
"over Gallium asahi (AGX GPU through D3DKMT)". It was softpipe.**
`targets/d3d10umd/meson.build:24` links only `driver_swrast`, so ninja never
compiled the asahi driver and therefore never discovered that it *could not* be
compiled.

The defect was not the wrong string. It was that **the claim and the artifact
had independent sources of truth**: a human wrote the manifest, the build
produced the binary, and nothing compared them. Had it shipped, every
measurement taken afterwards would have inherited the lie — and a software
rasteriser is exactly the kind of backend that looks plausible until you
measure performance.

`umd/tools/verify-backend-provenance.py` inverts the direction. It reads the
built PE — COFF symbols from the unstripped image, string literals from the
shipped one — decides what is actually linked in, and **emits the manifest's
`Backend:` line itself**. `build-macos.sh` cannot state a backend; it can only
ask, and a mismatch fails the build with a non-zero status and writes no
manifest at all.

Fail-closed rules, in order of what they catch:

1. A non-`none` claim with **no** positive evidence fails. *Absence of evidence
   is never confirmation* — that is precisely the trap above.
2. A claim contradicted by evidence of a different backend fails.
3. A `none` claim with evidence of any backend fails.
4. A stripped image with no string evidence for a non-`none` claim fails under
   rule 1: **unverifiable is a failure, not a pass.**

Verified both directions on the real artifact: this driver claims `none` and
passes; the same binary claiming `asahi` fails with exit 3 and no manifest is
written. The gate is live now, while the claim is trivially `none`, rather than
added later when it would matter — so it is exercised on every build instead of
being trusted the first time it is needed.

Software backends carry an explicit `SOFTWARE rasteriser — not the GPU` label
in the manifest line, because the incident showed that a bare name like
`softpipe` is not loud enough to survive being skim-read.

### 9.9 Recommendation

**Adopt Triton + DXVK. Drop D3D10-first; target D3D11 directly.** Revised
sequence:

1. **Win32 external memory in Honeykrisp** (§9.2) — the one hard prerequisite,
   and the only place the prior art does not transfer.
2. Vendor Triton; replace its ~100 transport lines with D3DKMT/`AppleAgxWddm`.
3. Build the four-binary ARM64 package (§9.6) with the registration layer §8.
4. Integrate against the miniport once `StartDevice` is real.
5. D3D12 later — still a different DDI (§3, Milestone 7), and `vkd3d-proton` in
   `gpu/vkd3d-port/` is still the right reference for its explicit-state model.

**What would change this back:** if reading the Triton source shows its DDI↔API
bridge is materially entangled with virtio semantics rather than just virtio
*transport* — the `OPAQUE_WIN32_KMT` gap is a hint that the boundary may be less
clean than the line count suggests. That is the first thing to check on the
source, and it is cheap to check.


---

## 10. Falsifier tested against the Triton source

§9.9 named the condition that would reverse the reversal: *"if the Triton
source shows its DDI↔API bridge is entangled with virtio semantics rather than
just virtio transport."* Both trees were made available. Read at
`/Users/dj/Developer/reference-utm-triton-umd/src/virtio/neptune/triton/`
(10,607 lines).

**Verdict: partially triggered — and precisely where predicted. The reversal
stands, but the scope and the estimate do not.**

### 10.1 The quarantine is real for the bulk, and absent for one subsystem

The claim was ~100 lines touching virtio behind a stdint-only bridge.
MEASURED: 111 virtio/Neptune concept mentions across `triton/`, so the count is
accurate. But six files do include `npt_*` headers, and *which* header each
pulls in is the whole story:

| File | npt include | Verdict |
| --- | --- | --- |
| `tritonDDI.c` (1035) | `npt_common.h` | config — portable |
| `tritonDxgi.c` (1323) | `npt_env.h` | env/config — portable *wiring* (but see §10.2) |
| `tritonShader.c` (818), `tritonDxbc.c` (1585) | `npt_workaround.h` | host-quirk gates — see §10.3 |
| `tritonResource.c` (1152) | `npt_shared_texture.h` **and `virtio/virtio-gpu/wddm_hw.h`** | **the VIOGPU ABI, directly in the resource layer** |
| `tritonSharedBridge.c` (134) | — | the bridge itself; expected |

`tritonSharedBridge.h` genuinely is a clean stdint boundary. But the *concepts*
crossing it are not transport: `blob_id`, VM-global `res_id`, dmabuf export and
"Venus-style import". And `tritonPresent.h` does not use the bridge at all — it
includes `virtio/virtio-gpu/wddm_hw.h` directly and types a VIOGPU escape into
its own API (`tritonPresentEscape(pD, VIOGPU_ESCAPE *esc)`), stating plainly:

> *"Presentable resources themselves are ordinary exportable textures bound to
> virtio-gpu blob resources; the KMD scans them out directly, so there is no
> host swapchain or per-present host command."*

That is a **memory model**, not a wire format. It is not swappable by replacing
a transport.

### 10.2 What transfers, split by line count

| Portable — inherit | Lines |
| --- | --- |
| `tritonDDI.c`, `tritonState.c`, `tritonView.c`, `tritonQuery.c`, `tritonShader.c`, `tritonDxbc.c` | **5,926** |

This is the DDI→API bridge, and it is exactly the body of work whose existence
refuted §1.1(a). **That refutation stands** — the measurement in §9.1 and this
source agree.

| Not portable — reimplement | Lines |
| --- | --- |
| `tritonResource.c` sharing half, `tritonSharedBridge.c`, `tritonPresent.[ch]`, and the allocation-backing decisions inside `tritonDxgi.c` | ~2,700 |

What *does* transfer from the presentation path is its **wiring pattern**, and
that is worth having: `pfnPresentCb(hRTDevice, &cb)` against a `hKMAllocation`
and `hKMContext`, `pfnSetDisplayModeCb`, the full DDI table (`pfnPresent`,
`pfnPresent1`, `pfnBlt`, `pfnBlt1`, `pfnRotateResourceIdentities`,
`pfnResolveSharedResource`), and one hard-won detail worth more than its size —
the kernel context is created **lazily**, because *"creating it during the
runtime's device probe leads the runtime to reject the adapter"*
(`tritonPresent.h`). We would have found that the slow way.

So: **structure yes, substance no.**

### 10.3 A second instance of the same conflation

`npt_workaround.h` is read by the *shader* path and, by its own documentation,
carries *"the host backend's workaround flags… Each bit names a shader/cap
patch the guest applies ONLY when the bit is set… **These compensate for a
specific host backend's defects, not general correctness.**"*

So Triton's DDI layer already contains backend-specific shader patches, gated
on flags the host reports. They are cleanly gated and default clear, so they
are harmless to inherit — but they demonstrate that this layer is not
backend-agnostic in principle, only in the fortunate case where the backend has
no defects worth patching. AGX will need its own bits, and the hooks at least
already exist.

### 10.4 The lesson about the "~100 lines" figure

It is accurate as a count and misleading as a portability estimate, because the
lines are **concentrated in exactly the subsystem that cannot be reused**. A
line count measures dispersion, not depth. Ten lines that encode a memory model
cost more to replace than a thousand that pass a struct through.

**And I made the mirror-image error one step earlier.** I conceded §1.1(b) —
"presentation is new code either way" — the moment I was told `tritonDxgi.c`
exists. It does exist, and its wiring is genuinely reusable; but what it
presents is virtio blobs. I accepted a claim's *shape* without checking its
*substance*, which is the same class of mistake I had just criticised in myself
for (a), inverted. **Objection (b) was more right than I allowed.**

### 10.5 The external-memory gap is confirmed as the critical path

§9.2 predicted the gap from both sides: DXVK already queries
`OPAQUE_WIN32_KMT_BIT`/`OPAQUE_WIN32_BIT` (`d3d11_features.cpp:294-295`) while
Honeykrisp advertises only Linux handle types
(`hk_physical_device.c:68-73,164`).

The Triton source confirms this is *the* integration point, not a side issue.
Their entire sharing and scanout path is dmabuf export/import bound to virtgpu
blobs — the exact mechanism we would replace with `OPAQUE_WIN32_KMT`. So the
Honeykrisp Win32 external-memory work is not adjacent to the port; **the port's
largest reimplementation sits directly on top of it.**

### 10.6 Revised recommendation and estimate

**Still Triton + DXVK, still D3D11 direct.** Nothing about the Mesa route
improved, and 5,926 portable lines of DDI→API bridge is a real head start on
the part that dominated my original objection.

But the estimate changes:

| | |
| --- | --- |
| DDI bridge — vendor and adapt | ~2–3 months |
| Sharing + present — **reimplement** on Win32 external memory | the schedule risk, unscheduled |
| Honeykrisp `KHR_external_memory_win32` / `_semaphore_win32` / `_fence_win32` | **now on the critical path**, not beside it |

**2–5 months was too optimistic. 4–8 months is the honest range**, and the
external-memory work must be sequenced first because the largest piece of new
code depends on it.

**What would change this again:** if the Honeykrisp Win32 external-memory work
turns out to be more than the three handle-type backends §9.2 scoped — for
instance if AGX allocations cannot be given a D3DKMT global handle with the
lifetime semantics `OPAQUE_WIN32_KMT` requires. That is the next thing worth
checking, and it is checkable in the winsys port rather than by reading more
prior art.


---

## 11. The DXVK attachment, and a correction to "zero patches"

The vendored bridge reaches its backend through exactly one extern,
`npt_d3d11_create_device_internal`, whose signature is `D3D11CreateDevice`'s.
`umd/compat/aurora_d3d11_factory.c` implements it. That is the whole
attachment — everything beneath the bridge is an ordinary `ID3D11Device`.

### 11.1 DXVK must be built differently for a UMD than for an application

We have been repeating that DXVK 3.0.2 cross-builds for aarch64 with zero
patches. **That is true for an app-local deployment and false for use inside a
UMD**, and the difference is not cosmetic.

MEASURED in DXVK 3.0.2:

| | |
| --- | --- |
| `meson.build:128` | `dxvk_name_prefix = ''` on the **Windows** branch |
| `meson.build:168` | `dxvk_name_prefix = 'dxvk_'` on the non-Windows branch |
| `meson.build:108` | `lib_dxgi = cpp.find_library('dxgi')` |
| `src/d3d11/meson.build:73` | Windows: `d3d11_dxgi_deps = [ lib_gdi32, lib_dxgi ]` |
| `src/d3d11/meson.build:77` | non-Windows: `d3d11_dxgi_deps = [ dxgi_dep ]` |

Two consequences, both fatal in a UMD and neither visible in an app:

1. **A stock Windows build produces `d3d11.dll` and `dxgi.dll`** — the names of
   the very runtime that loads us. Our driver is loaded *by* the system
   `d3d11.dll`; resolving that name again returns the module already in the
   process, and `D3D11CreateDevice` would re-enter the runtime, which would
   select this UMD, which would call the factory again. Unbounded recursion in
   the application's process on its first device create.
2. **DXVK's `d3d11` imports plain `"dxgi.dll"` by name on Windows**, so inside
   our process it binds to the **system** DXGI — which enumerates dxgkrnl
   adapters, not Vulkan physical devices. It would be asking the wrong DXGI for
   an adapter.

**What `gpu/dxvk-port` needs to change** (two lines, and the non-Windows branch
already shows the shape):

- give `dxvk_name_prefix` a non-empty value on the Windows branch, so the
  outputs are e.g. `AuroraDxvkD3D11.dll` / `AuroraDxvkDXGI.dll`; and
- take the `d3d11_dxgi_deps = [ dxgi_dep ]` branch on Windows too, so DXVK's
  `d3d11` imports **its own** prefixed dxgi rather than the system one.

`AURORA_DXVK_D3D11_DLL` in the factory is a macro precisely so the loader and
the packaging agree by construction rather than by convention.

This is the same lesson as §10.4 wearing different clothes: **build-verified is
not deployment-verified.** A thing can compile perfectly and still be wrong for
the position it is being placed in.

### 11.2 A UMD must load its backend by absolute path

A UMD is loaded out of the driver store, and the application's directory and
current directory are arbitrary — and attacker-influenced. A bare
`LoadLibrary("AuroraDxvkD3D11.dll")` searches those first, so a file with that
name dropped beside *any* D3D application would be loaded into every process
that touches the GPU.

The factory resolves its own module's directory with `GetModuleHandleEx` +
`GetModuleFileName` and loads the absolute path with
`LOAD_WITH_ALTERED_SEARCH_PATH`, so the backend and its own dependencies
resolve beside the driver rather than beside the application.
