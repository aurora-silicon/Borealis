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

## Autonomous `.75` validation

`validate-vulkan-75.ps1` turns the existing probes into a bounded, auditable
Windows run. It records stdout, stderr, exit status, duration, and SHA-256 for
every executable; exercises loader/ICD enumeration, Vulkan 1.4 advertisement,
compute, meta image copy, offscreen render/readback, repeated one-frame process
exit, 120-frame present, and a longer present; then captures raw AGCF/AGAF and
`agx-submit-query` health before the first test and after every batch. Existing
AGCF/AGAF bytes form the baseline, so stale evidence from a previous driver
lifetime is not misreported as a new failure; any later change fails the run.
It never clears the first-failure registry values.

Stage `vkprobe-arm64.exe`, `icdprobe-arm64.exe`, `vkcompute-arm64.exe`,
`vkcube-arm64.exe`, `vulkan_asahi.dll`, and an `agx-submit-query*.exe` under one
bundle root, then run from an interactive Windows desktop session:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\validate-vulkan-75.ps1 `
  -BinDir C:\NTASI\vulkan -OutDir C:\NTASI\results\vulkan-75 `
  -RepeatCount 20 -LongFrames 1200
```

Use `-SkipWindowed` only for a session-0/headless pass; it deliberately does
not count as WSI validation. Without that switch the harness compares its own
session ID with `WTSGetActiveConsoleSessionId` and refuses all windowed cases
unless they match and are nonzero. Thus invoking the full suite directly over
OpenSSH cannot accidentally become “WSI proof.” If `vulkaninfo.exe` or
`deqp-vk.exe` is staged the harness runs it too. `-RequireVulkanInfo` and
`-RequireCts` make absence a hard failure. Without CTS, the summary says it was
skipped and makes no conformance claim. Every native command is polled at
250 ms and has a deadline; no command can wait forever. A line beginning
with `FAIL:` in either redirected stream also fails that case even if a stale
probe returns zero or faults later during cleanup. The offscreen batch repeats
the draw with culling disabled, so a clear-only image can be separated from a
front-face/cull convention error without weakening the primary oracle.
