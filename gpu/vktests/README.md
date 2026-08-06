# vktests — Vulkan execution tests for Windows-on-Apple-Silicon

Sibling of `gpu/vkprobe`. Where `vkprobe` answers *"is there a device?"*, these
answer *"does it compute, and does it rasterise?"*

| Binary | What it proves |
| --- | --- |
| `vkcompute-{arm64,x64}.exe` | Headless: runs a SPIR-V compute shader and verifies the results numerically. This is the compute answer. |
| `vkcube-{arm64,x64}.exe` | Windowed Win32 surface + swapchain + spinning cube. `--offscreen` renders without a swapchain and prints an ASCII picture of the cube; `--probe-surface` reports what WSI advertises. |

`--offscreen` is the one to reach for first after compute: it answers "does the
Apple GPU rasterise correctly?" over SSH, which the windowed path cannot,
because a windowed swapchain needs an interactive session — see task #8's
report for why a headless swapchain smoke test is not meaningful.

## House rules (same as `gpu/vkprobe`)

- Pure C99, **no Vulkan SDK headers**. `vkmini.h` is the hand-declared ABI
  subset, with a compile-time `sizeof` assertion on every structure, so a wrong
  layout fails the build instead of corrupting a driver call at runtime.
- Every Vulkan entry point is resolved dynamically from `vulkan-1.dll`, so the
  programs start where no Vulkan runtime exists and can *report* that fact
  rather than failing to load.
- `-mconsole`, **not** `-municode`: these define `main()`, and `-municode`
  selects the GUI CRT startup object, which then fails to link with
  `undefined symbol: wWinMain`.
- GLSL sources are committed next to the generated SPIR-V headers, so
  `make shaders` regenerates them, but the build needs no glslang.

`vkmini.h` being shared by both programs is a deliberate departure from
vkprobe's strictly single-file style: ~45 hand-transcribed structures are too
many to duplicate, and centralising them means the size assertions are written
once.

## `make check`

The import audit is not ceremony — the equivalent one in `gpu/vkprobe` has
caught three real packaging bugs here. `vkcube` legitimately needs
`user32`/`gdi32`, so the audit uses an **explicit allow-list**
(`KERNEL32|USER32|GDI32|ucrt/api-ms-win-crt`) rather than being relaxed to
accept anything: any other import still fails the build, as does a static
`vulkan-1.dll` import.

```
make -C gpu/vktests check     # builds both arches and audits them
make -C gpu/vktests shaders   # regenerate SPIR-V from the GLSL (needs glslang)
make -C gpu/vktests sha
```

Binaries are not committed (`*.exe` is ignored repo-wide).
