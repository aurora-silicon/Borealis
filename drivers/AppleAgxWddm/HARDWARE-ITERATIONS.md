# Apple AGX WDDM hardware iterations

This is the append-only record for driver packages that were actually loaded
on hardware. Each entry identifies the tested artifact, the bounded test, and
the observed result. A failed experiment remains here when the next version
supersedes its implementation.

## 0.1.688 — rejected: recursive MSAA capability query

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole AppleAgxWddm package, devnode `CM_PROB_NONE`
- KMD SHA-256: `C88AAE83E0D5FFC863DF69AD83269E9FBD0DB52930B6E9C0F6D6BFDA65F99E71`
- Triton SHA-256: `12C28ABEBD9CA437773D5113CE498ABD69C375ABA65FBA60A3A4EA4A5CFE944C`
- Guest log epoch: `bf7a1a2e-5d3f-4dbc-b961-1fa4906c9da1`
- Baseline health: DWM responding; no TDR, poison, or bugcheck; four KMD
  submissions and one complete scanout after startup.
- Test: the ARM64 `d3d11-format-probe.exe` was run once with a 30-second bound
  and once with a 60-second bound, using a fresh explicit
  `C:\aurora\logs\probe688-triton.log`. Both runs timed out and were killed.
  The second run advanced only through formats 1 and 2.
- Root cause: Triton's outer D3D device finalization recursively called the
  nested device's `CheckMultisampleQualityLevels`; the first exact 4x query
  took roughly one minute. This design was rejected before launching Edge.
- Preserved host evidence:
  `build/gputriage/edge-0.1.688/probe-bounded.txt` and
  `build/gputriage/edge-0.1.688/probe-timeout-state.txt`.
