# Borealis Windows port — non-Mesa artifacts

Companion directory to the read-only Mesa reference worktree
(`$ASAHI/worktrees/mesa-agx-failclosed-g15-g17`) and its
scratch copies. Everything under `src/kmd-uapi-core/` and
`src/kmd-syncobj-core/` is the KMD contract (byte-exact ABI mirror + syncobj
semantic model); this directory holds artifacts that sit *alongside* Mesa
source without being Mesa source themselves, and don't belong inside either
of those two host-testable seams.

Plan: `docs/gpu/honeykrisp-h1-execution.md`.

## `overlay/`

The Windows `drm-uapi/` include overlay (plan SS5.3): a shadow include
directory that lets the *real, unmodified* MIT `asahi_drm.h` from the mesa
worktree compile on a host with no `<sys/ioctl.h>`/`<sys/ioccom.h>` (i.e.
Windows), by pre-defining `drm.h`'s own include guard and supplying its
symbols from `src/kmd-uapi-core/kmd_uapi.h`'s already-pinned primitives. See
`overlay/ntagx_drm_compat.h`'s header comment for the full mechanism, and
`overlay/overlay_smoke_test.c` for the cross-syntax-check + its verified
invocation and results (honeykrisp-h1-execution.md Step 2 VERIFY).

Future Mesa-facing meson wiring (`-I` ordering: this dir first, then
`src/kmd-uapi-core`, then the mesa worktree's `include/`) is plan step 8,
out of scope here — this directory is deliberately Mesa-independent so it
can be exercised standalone on this host without a toolchain.
