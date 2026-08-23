#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Host test gate for AppleAgxGpu. This runs every piece of AppleAgxGpu.sys's
# logic that has zero WDK/MMIO/firmware dependency:
#
#   1. src/portable -- the driver's own portable slice (ioctl argument
#      validation, device->VM->BO->queue object-table bookkeeping, and the
#      Windows CTL_CODE <-> ntasi ioctl-id dispatch decode). Equivalent to
#      `make -C src/portable test` (see src/portable/Makefile / the original
#      gpu/agxkmd/Makefile's own `make test` target).
#   2. cores/* -- every GPU driver-core seam this KMD links against
#      (agxkmd.h's #include list) plus the sibling seams this port also
#      vendors per its task brief (agx-genxml-pack-core, kmd-extmem-core,
#      ntagx-shim). Each seam is run standalone via its own, UNMODIFIED
#      Makefile (`make -C cores/<seam> test`) -- these are gate-tested
#      elsewhere and are not touched by this script beyond invocation.
#
# CONDITIONAL: cores/kmd-uapi-conformance-core. Its `make test` needs a real,
# pinned checkout of the mesa-agx-failclosed-g15-g17 worktree
# (MESA_WORKTREE, default $ASAHI/worktrees/mesa-agx-failclosed-g15-g17 --
# see cores/kmd-uapi-conformance-core/README.md "Re-pinning") to diff
# kmd_uapi.h's struct layout against the real upstream asahi_drm.h/drm.h.
# It runs automatically when that checkout exists at MESA_WORKTREE (or the
# standard local path), and otherwise skips with an explicit note. To run it
# against another pinned checkout:
#   make -C cores/kmd-uapi-conformance-core MESA_WORKTREE=/path/to/worktree test

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

pass_count=0
fail_summary=""

run_suite() {
    label=$1
    dir=$2

    echo "==> $label ($dir)"
    if ( cd "$root/$dir" && make test ); then
        pass_count=$((pass_count + 1))
    else
        fail_summary="$fail_summary\n  - $label ($dir)"
    fi
    ( cd "$root/$dir" && make clean ) >/dev/null 2>&1 || true
    echo
}

run_script_suite() {
    label=$1
    dir=$2
    script=$3

    echo "==> $label ($dir/$script)"
    if ( cd "$root/$dir" && "$script" ); then
        pass_count=$((pass_count + 1))
    else
        fail_summary="$fail_summary\n  - $label ($dir/$script)"
    fi
    echo
}

# 1. The driver's own portable slice.
run_suite "AppleAgxGpu portable (src/portable)" "src/portable"

# 1b. The start-telemetry record's frozen ABI. Not a cores/ seam: the record
#     is a driver-private contract between src/driver/telemetry.c and a human
#     with a `reg query` hex dump, so it is tested next to the driver.
run_suite "AppleAgxGpu start telemetry" "tests/telemetry"

# 2. Every vendored driver-core seam, standalone, via its own Makefile.
run_suite "agx-cmdstream-core"   "cores/agx-cmdstream-core"
run_suite "agx-async-sync-core"  "cores/agx-async-sync-core"
run_suite "agx-dsd-core"         "cores/agx-dsd-core"
run_suite "agx-bo-backing-core"  "cores/agx-bo-backing-core"
run_suite "agx-sync-wait-core"   "cores/agx-sync-wait-core"
run_suite "agx-resource-core"    "cores/agx-resource-core"
run_suite "agx-recovery-core"    "cores/agx-recovery-core"
run_suite "agx-carveout-core"    "cores/agx-carveout-core"
run_suite "agx-rtkit-transport-core" "cores/agx-rtkit-transport-core"
run_suite "agx-time-core"        "cores/agx-time-core"
run_suite "agx-timestamp-object-core" "cores/agx-timestamp-object-core"
run_suite "agx-uat-core"         "cores/agx-uat-core"
run_suite "agx-genxml-pack-core" "cores/agx-genxml-pack-core"
run_suite "agx-initdata-core"    "cores/agx-initdata-core"
run_suite "agx-hwdata-iomap-core" "cores/agx-hwdata-iomap-core"
run_suite "agx-hwdata-perf-core" "cores/agx-hwdata-perf-core"
run_suite "kmd-uapi-core"        "cores/kmd-uapi-core"
run_suite "kmd-syncobj-core"     "cores/kmd-syncobj-core"
run_suite "kmd-extmem-core"      "cores/kmd-extmem-core"
run_suite "apple-pmgr-core"      "cores/apple-pmgr-core"
run_suite "agx-start-guard-core" "cores/agx-start-guard-core"
run_script_suite "shared AppleRtkit ASC/runtime" "../AppleRtkit" "./tests/run-host-tests.sh"
run_suite "ntagx-shim"           "cores/ntagx-shim"

mesa_worktree=${MESA_WORKTREE:-$HOME/Developer/Asahi/worktrees/mesa-agx-failclosed-g15-g17}
if [ -d "$mesa_worktree/.git" ] || git -C "$mesa_worktree" rev-parse --git-dir >/dev/null 2>&1; then
    echo "==> kmd-uapi-conformance-core (cores/kmd-uapi-conformance-core)"
    if ( cd "$root/cores/kmd-uapi-conformance-core" &&
         make MESA_WORKTREE="$mesa_worktree" test ); then
        pass_count=$((pass_count + 1))
    else
        fail_summary="$fail_summary\n  - kmd-uapi-conformance-core (cores/kmd-uapi-conformance-core)"
    fi
    ( cd "$root/cores/kmd-uapi-conformance-core" && make clean ) >/dev/null 2>&1 || true
    echo
else
    echo "==> SKIPPED: kmd-uapi-conformance-core (cores/kmd-uapi-conformance-core)"
    echo "    external pinned Mesa checkout not found at $mesa_worktree"
    echo
fi

if [ -n "$fail_summary" ]; then
    echo "FAILED suites:$fail_summary"
    exit 1
fi

echo "AppleAgxGpu host tests: $pass_count/$pass_count suites passed"
