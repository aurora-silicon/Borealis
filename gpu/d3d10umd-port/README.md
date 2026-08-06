# D3D10 user-mode display driver — Mesa `d3d10umd` port

The shipped D3D10 driver is **Mesa's `d3d10umd` Gallium frontend**, cross-built
for aarch64-windows. `umd/` owns the registration and packaging layer (the INF
fragment, `UserModeDriverName`, the DDI probe); this directory owns the DLL.

The build spec came from `umd/README.md` §7, verified against the real Mesa
tree. What is here is that spec executed, plus what executing it found.

```
MESA_SOURCE=... TOOLCHAINS=... ./build-windows.sh arm64 softpipe   # default
MESA_SOURCE=... TOOLCHAINS=... ./build-windows.sh arm64 asahi      # blocked
```

## The DLL name is a coordination point

`-Dgallium-d3d10-dll-name` defaults to `libgallium_d3d10`. It must equal the
name in `drivers/AppleAgxWddm/AppleAgxWddm.inx`'s `UserModeDriverName` strings
**and** its `CopyFiles`, or step 1 of UMD loading resolves a file that is not in
the driver store — an adapter that never binds a UMD, with no error anywhere.
That name is `AuroraD3D11`. One DLL serves D3D10 now and D3D11 later, so it is
version-neutral on purpose. **Do not change it without telling the miniport
owner first.**

## Why `softpipe` and not `llvmpipe`

Upstream's software configuration is llvmpipe, which needs an LLVM built for
`aarch64-w64-mingw32`. This host has none — the Honeykrisp cross build
configures Mesa with `-Dllvm=disabled` for the same reason. `softpipe` is the
same isolation experiment without the dependency: a complete, loadable D3D10 UMD
whose only requirement is the D3D runtime. Building it first separates "the Mesa
port is broken" from "the miniport is broken", which are otherwise
indistinguishable once an adapter exists.

## Patches

Two, both real aarch64/configuration defects in upstream Mesa, both found by the
software build and both narrow:

- `0001-d3d10umd-aarch64-breakpoint.patch` — `AssertFail()` emits
  `__asm("int3")` under a bare `#if defined(__GNUC__)`, an ISA assumption
  wearing a compiler test. `brk #0` on AArch64.
- `0002-d3d10umd-needs-the-tgsi-block.patch` — the whole TGSI/ureg source list
  in `src/gallium/auxiliary/meson.build` sits inside `if with_gfx_compute`,
  which is true only for OpenGL/Vulkan/CLC/VA/MediaFoundation. `d3d10umd`'s
  shader path *is* ureg (`ShaderTGSI.c`), so without OpenGL it compiles and then
  fails to link on `ureg_*`. Declaring the dependency is the fix; enabling
  OpenGL to get TGSI as a side effect would make the UMD carry a GL stack it
  never calls.

Neither is upstreamed yet; there is no reason either would be rejected.

## The `asahi` configuration is blocked, and not on the miniport

**First, a trap this build script deliberately fails closed on.**
`targets/d3d10umd/meson.build:24` links only `driver_swrast` into the DLL —
`driver_asahi` is referenced nowhere under `targets/` or `frontends/d3d10umd`.
Measured here: configuring with `-Dgallium-drivers=asahi,softpipe` and asking
ninja for `AuroraD3D11.dll` **succeeds**, builds the identical 581 targets as
the software configuration, and produces a software driver wearing an "asahi"
label. Nothing warns. So the asahi path builds `libasahi.a` *first* and refuses
to emit an artifact at all until both that and a real `driver_asahi` link exist.


`d3d10umd` reaches its driver through one extern, `d3d10_create_screen()`
(`targets/d3d10umd/d3d10_gdi.c`, 99 lines, hardwired to swrast). Pointing that
at `agx_screen_create()` is the *small* part. The blocker is that
`src/gallium/drivers/asahi` has never been built for Windows at all, and the gap
is measured, not guessed:

| | |
| --- | --- |
| `src/gallium/drivers/asahi` | 13 238 lines |
| of which in files that include `<xf86drm.h>` / `drm-uapi/*` | 4 977 (37.6%) |
| distinct libdrm functions called | 6 (`drmSyncobj*`), 25 call sites |
| `drm_asahi_*` / `DRM_ASAHI_*` tokens in `agx_pipe.c` + `agx_batch.c` | 39 |
| existing `#ifdef _WIN32` conditioning in the driver | **none** |
| `src/gallium/winsys/asahi/drm` | 42 lines, entirely DRM; no salvage |

The two structural problems, in order of difficulty:

1. **`agx_batch.c` builds `struct drm_asahi_submit` and issues
   `DRM_IOCTL_ASAHI_SUBMIT` directly**, bypassing the `agx_device_ops_t` seam
   that the Windows winsys implements. Honeykrisp had the identical problem in
   `hk_queue.c` and patch 0006 is what fixed it; the Gallium side needs the
   analogous work. Until then the driver does not merely fail to compile — its
   submission path has no Windows implementation to be routed to.
2. **Resource import/export is dmabuf/PRIME/`renderonly`-shaped**
   (`agx_resource_from_handle` asserts `WINSYS_HANDLE_TYPE_FD`;
   `DRM_FORMAT_MOD_*` appears 22 times). DXGI shared surfaces are
   `D3DKMT_HANDLE`-shaped. This is the layer that has to be rewritten rather
   than conditioned.

Meson also fails unhelpfully today: `with_gallium_asahi` is not OS-gated,
`dep_libdrm` silently becomes a null dependency on Windows (`meson.build:1928`),
so configuration *succeeds* and the build dies at the first
`#include <xf86drm.h>` in `agx_state.h:9`.

**The invariant that must hold when this is built.** `d3d10_create_screen()` is
where the one-allocator property is preserved or lost. `agx_screen_create()`
sets `dev.fd` and then calls `agx_open_device()`, which on Windows requires
`dev->ops`/`dev->hdev` to have been preset by the winsys open — exactly as
`hk_device.c` does. So the Gallium seam must call
`agx_d3dkmt_open_device(&screen->dev, &luid)` before `agx_open_device()`, using
the same `agx_d3dkmt_enumerate_adapters()` the ICD uses, and must not introduce
a second open path. If the D3D10 UMD opens the GPU any other way, Vulkan and
D3D end up with two allocators again and it will look correct right up until
shared surfaces are needed. That is a build-time assertion worth writing, not an
aspiration.

## Proof level

The software configuration compiles, links, and passes PE/export/import audits
on the macOS host. It has **not** been loaded by a D3D runtime — this host has
no Windows. The `asahi` configuration does not build; see above.
