# Vendored Triton — build status

MEASURED on this host. Reproduce with `umd/tools/build-vendor-check.sh`.

## All six portable translation units compile for Windows ARM64

Toolchain `aarch64-w64-mingw32-clang` (llvm-mingw 20260616), against the pinned
WDK 26100.6584 / SDK 26100.6584 headers staged by `umd/build-macos.sh`, with
Aurora's substitutions for the transport seam in `umd/compat/`.

| translation unit | result |
| --- | --- |
| `tritonDDI.c` | compiles |
| `tritonState.c` | compiles |
| `tritonView.c` | compiles |
| `tritonQuery.c` | compiles |
| `tritonShader.c` | compiles |
| `tritonDxbc.c` | compiles |

**This is the empirical form of the portability claim in `umd/README.md` §10.2.**
It was previously an argument from reading `#include` lines; it is now a build
result. 6,752 vendored lines, unmodified, compile in this tree.

## The seam turned out to be one symbol

The vendored DDI layer reaches the virtio-specific present path through
**exactly one** symbol — `tritonPresentEnsureKernelContext` — and contains
**zero** `VIOGPU` references. The substitution is therefore:

| Aurora file | replaces | why |
| --- | --- | --- |
| `compat/npt_common.h` | Neptune's | upstream is a C11-threads-on-Win32 shim; only its tail (virtio capset, Wine unixlib) is transport-specific |
| `compat/npt_workaround.h` | Neptune's | host-backend quirk bits; values preserved, all read clear for AGX |
| `compat/npt_log.c` | Neptune's logger | `OutputDebugStringA`: a UMD runs inside the application's process and has no console |
| `compat/tritonPresent.[ch]` | upstream's | upstream includes `virtio/virtio-gpu/wddm_hw.h` directly and types a `VIOGPU_ESCAPE` into its API — the one part that cannot be re-pointed |

## Original implementation surface — 55 symbols, from the linker

Not from reading the source: computed as *undefined minus defined* across the
six objects, so it is exactly what must exist for this to link.

- **`npt_d3d11_create_device_internal`** — the D3D11 factory. **This is the
  DXVK attachment point**, and there is only one of it. Everything above it is
  an ordinary `ID3D11Device`.
- **`IID_ID3D11Device1..3`, `IID_ID3D11DeviceContext1..3`** — COM GUIDs; link
  `-ldxguid`/`-luuid`.
- **`tritonInstallDXGIFuncs`** — the DXGI DDI table installer, i.e. the
  presentation path to be written against `OPAQUE_WIN32_KMT`.
- **~40 `tritonResource*` / `tritonCalcPrivate*Size` / tiled-resource entries** —
  the resource layer, the other half of the reimplementation.
- **`AuroraUmdLogImpl`** — provided by `compat/npt_log.c`; listed because the
  check is run per-object.

That list is the work item, and it is short because the bridge really is
separable.

## Current result — link closed and ARM64 bundle emitted

Aurora now supplies the missing resource and DXGI surfaces in
`umd/compat/tritonResource.c` and `umd/compat/tritonDxgi.c`, alongside the
existing present/factory/logging seams. `build-vendor-check.sh` compiles both
halves and reports **0 unresolved project symbols**; system CRT calls and the
six D3D11 COM IIDs resolve from the final link libraries.

`umd/build-macos.sh` emits and audits:

- `AuroraD3D11Triton.dll` — ARM64, exports only `OpenAdapter10_2`, contains
  the vendored Triton implementation and Aurora seams;
- `dxvk_d3d11.dll` + `dxvk_dxgi.dll` — the UMD-safe renamed backend pair;
- `TRITON-BUILD-MANIFEST.txt` and SHA-256 sums for all three.

Ordinary resources are real DXVK objects; Honeykrisp's Windows winsys backs
them through D3DKMT/dxgkrnl. Shared/open/present resources fail closed until
Honeykrisp exposes `OPAQUE_WIN32_KMT` import/export. Aurora deliberately does
not allocate a second unaliased WDDM surface, because that would present
stale/zero storage while appearing to work.
