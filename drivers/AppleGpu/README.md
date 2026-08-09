# AppleGpu — AGX render-node driver, staged offline

Status: host-tested probe gate only. No `.sys`, no hardware contact, no
firmware interaction. This directory is the in-repo home of the future
non-WDDM AGX kernel-mode driver described by `drivers/AppleAgxGpu/README.md`
(the architecture, the vkd3d-proton gap analysis, the firmware story, and
the staged plan live there — read it first).

Current target coverage: J414s (T6020/G14S).

Current contents:

- `AppleGpuProbeCore.{c,h}` — the fail-closed device/firmware acceptance
  rule: exactly `(chip 0x6020, AGX generation 14, variant 'S',
  1..2 clusters, firmware-compat 13.5.0)` with m1n1's firmware-compat
  folding reproduced verbatim (citations in the header). Everything else
  is rejected before any hardware would be touched.
- `tests/run-host-tests.sh` — pure-C11 host tests in the platform
  pattern; picked up automatically by `tests/run-platform-host-tests.sh`.

Deliberately absent (and why):

- The ioctl surface, syncobj state machine, UAT codec, cmdstream and
  initdata seams already exist host-tested in the sibling prior art
  (`windows-on-apple-silicon/src/`, mirrored on this repo's
  `djdeveloper/feat/gfx` branch). Re-vendoring them here before the KMD
  compile stage (plan stage G2) would create a second copy to keep in
  sync for no benefit.
- No `.inx`/`.vcxproj` yet: the driver shape (device interface GUID,
  demand-start service, METHOD_BUFFERED ioctls) is pinned by the prior
  art's `gpu/agxkmd/README.md` and re-parameterized for T6020 at G2.

Rules this driver inherits unconditionally: demand-start, never
boot-critical; a load or probe failure must degrade to the existing
display path and must never affect the platform bring-up baseline.
