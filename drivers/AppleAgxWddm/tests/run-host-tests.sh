#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for AppleAgxWddm's portable cores.
#
# Convention matches the rest of the repo (see drivers/AppleDart/tests/): each
# suite is a standalone C11 main() built with strict warnings-as-errors against
# host clang with NO WDK on the include path, then rebuilt and rerun under
# ASan/UBSan when clang is available.
#
# tests/run-platform-host-tests.sh picks this up automatically by glob.

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-agx-wddm-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

compiler=${CC:-cc}

build_and_run() {
    name=$1
    shift
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -I "$root/core" "$@" -o "$out/$name"
    "$out/$name"
}

build_and_run agxw-contract \
    "$root/core/agxw_contract.c" \
    "$root/tests/AgxwContractTests.c"

build_and_run agxw-backing-pool \
    "$root/core/agxw_backing_pool.c" \
    "$root/tests/AgxwBackingPoolTests.c"

# The m1n1 checkout is a sibling of the repository root.  AURORA_M1N1_ROOT
# overrides the relative default so the suite also runs from a git worktree
# nested inside the repo (where ../../.. is not the repo's parent).
build_and_run agxw-backing-pool-parity \
    -I "${AURORA_M1N1_ROOT:-$root/../../../m1n1}/src" \
    "$root/tests/AgxwBackingPoolParityTests.c"

# The WDDM GET_PARAMS/GET_TIME implementation deliberately reuses the exact
# AppleAgxGpu portable producers. Build their J414s values in this driver's
# gate too, so integration cannot silently fall back to a zero-cluster record.
build_and_run agxw-properties \
    -I "$root/../AppleAgxGpu/cores/kmd-uapi-core" \
    -I "$root/../AppleAgxGpu/cores/agx-time-core" \
    -I "$root/../AppleAgxGpu/src/portable" \
    "$root/../AppleAgxGpu/cores/agx-time-core/agx_time.c" \
    "$root/../AppleAgxGpu/src/portable/agxkmd_t6020_params.c" \
    "$root/tests/AgxwPropertiesTests.c"

# The WDDM calibration DDI must correlate the exact nanosecond command-time
# domain used by AGX with a bracketing CPU QPC sample.  Keep the arithmetic and
# all fail-closed boundaries portable and exhaustively host-tested.
build_and_run agxw-clock \
    -I "$root/../AppleAgxGpu/cores/agx-time-core" \
    "$root/core/agxw_clock.c" \
    "$root/../AppleAgxGpu/cores/agx-time-core/agx_time.c" \
    "$root/tests/AgxwClockTests.c"

build_and_run agxw-history \
    "$root/core/agxw_history.c" \
    "$root/tests/AgxwHistoryTests.c"

# Page-table translation. -I into AppleAgxGpu's UAT core on purpose: this layer
# translates for that core rather than reimplementing it, and building against
# the real header is what proves the seam.
build_and_run agxw-paging \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_paging.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwPagingTests.c"

build_and_run agxw-dma-copy \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_dma_copy.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwDmaCopyTests.c"

build_and_run agxw-cdd-copy \
    -pthread \
    "$root/core/agxw_cdd_copy.c" \
    "$root/tests/AgxwCddCopyTests.c"

build_and_run agxw-render \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_render.c" \
    "$root/tests/AgxwRenderTests.c"

build_and_run agxw-memory \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_memory.c" \
    "$root/tests/AgxwMemoryTests.c"

build_and_run agxw-bo-backing \
    -I "$root/../AppleAgxGpu/cores/agx-bo-backing-core" \
    "$root/../AppleAgxGpu/cores/agx-bo-backing-core/agx_bo_backing.c" \
    "$root/../AppleAgxGpu/cores/agx-bo-backing-core/test_agx_bo_backing.c"

# TDR recovery is the exact Asahi fw_status halt/resume state machine. Keep its
# exhaustive ordered-write and bounded-poll gate in the unified KMD suite even
# though the WDK adapter itself is strict-cross-built below.
build_and_run agxw-recovery \
    -I "$root/../AppleAgxGpu/cores/agx-recovery-core" \
    "$root/../AppleAgxGpu/cores/agx-recovery-core/agx_recovery.c" \
    "$root/../AppleAgxGpu/cores/agx-recovery-core/test_agx_recovery.c"

build_and_run agxw-resources \
    -I "$root/../AppleAgxGpu/cores/agx-resource-core" \
    -I "$root/../AppleDisplay" \
    "$root/core/agxw_resources.c" \
    "$root/../AppleAgxGpu/cores/agx-resource-core/agx_resource.c" \
    "$root/../AppleDisplay/AppleDisplayDcpResourceCore.c" \
    "$root/tests/AgxwResourcesTests.c"

build_and_run agxw-hardware \
    "$root/core/agxw_hardware.c" \
    "$root/tests/AgxwHardwareTests.c"

build_and_run agxw-lifecycle \
    "$root/core/agxw_lifecycle.c" \
    "$root/tests/AgxwLifecycleTests.c"

build_and_run agxw-firmware \
    "$root/core/agxw_firmware.c" \
    "$root/tests/AgxwFirmwareTests.c"

build_and_run agxw-context0 \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_context0.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwContext0Tests.c"

build_and_run agxw-kernel-uat \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_kernel_uat.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwKernelUatTests.c"

build_and_run agxw-kernel-policy \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    -I "$root/../AppleAgxGpu/cores/agx-initdata-core" \
    -I "$root/../AppleAgxGpu/cores/agx-hwdata-iomap-core" \
    -I "$root/../AppleAgxGpu/cores/agx-rtkit-transport-core" \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_kernel_policy.c" \
    "$root/tests/AgxwKernelPolicyTests.c"

build_and_run agxw-vm \
    "$root/core/agxw_vm.c" \
    "$root/tests/AgxwVmTests.c"

# Context identity owns a real retain on agxw_vm and delegates persistent
# queue materialization to the same proven ledger used by AppleAgxGpu.
build_and_run agxw-context \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_vm.c" \
    "$root/core/agxw_context.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
    "$root/tests/AgxwContextTests.c"

build_and_run agxw-queue \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_queue.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_heap.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_heap_set.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue_backing.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_buffer_backing.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
    "$root/tests/AgxwQueueTests.c"

build_and_run agxw-submit \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_submit.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submit_plan.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_ring.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
    "$root/tests/AgxwSubmitTests.c"

# WDDM may remove an index-zero cross-pipe barrier only after exact paired
# Event-stamp, queue-record, slot-generation and scheduler-terminal proof.
# This suite also materializes preserved/elided plans and pins ring order.
build_and_run agxw-barrier-elision \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_barrier_elision.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_owner.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
    "$root/tests/AgxwBarrierElisionTests.c"

# The WDDM-only fragment-attachment A/B is implemented at the shared
# materializer seam. Exercise both the normal serializer and the opt-in
# suppression mode against one parsed attachment-bearing render plan.
build_and_run agxw-attachment-suppression \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submit_plan.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/test_agx_submission_materialize.c"

build_and_run agxw-completion \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_completion.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_owner.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_drain.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_completion.c" \
    "$root/tests/AgxwCompletionTests.c"

build_and_run agxw-uat-backend \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_uat_backend.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwUatBackendTests.c"

build_and_run agxw-scanout \
    "$root/core/agxw_scanout.c" \
    "$root/tests/AgxwScanoutTests.c"

build_and_run agxw-startmode \
    "$root/core/agxw_startmode.c" \
    "$root/tests/AgxwStartModeTests.c"

build_and_run agxw-tdr-policy \
    "$root/core/agxw_tdr_policy.c" \
    "$root/tests/AgxwTdrPolicyTests.c"

# INF gate. Catches structurally invalid registry data that is syntactically
# fine -- see the script's header for the REG_MULTI_SZ bug it exists to prevent.
python3 "$root/tests/check-inf-umd-registration.py"
python3 "$root/tests/check-render-package.py"
python3 "$root/tests/check-interface-version.py"
python3 "$root/tests/check-render-ddi-contract.py"
python3 "$root/tests/check-atomic-scanout-resource.py"
python3 "$root/tests/check-cdd-present.py"
python3 "$root/tests/check-optional-timing-ddi.py"
python3 "$root/tests/check-allocation-shadow.py"
python3 "$root/tests/check-backing-pool-contract.py"
python3 "$root/tests/check-submission-writeback.py"
python3 "$root/tests/check-cmdstream-packed-writes.py"
python3 "$root/tests/check-stack-workspaces.py"
python3 "$root/tests/check-utm-render-parity.py"
python3 "$root/tests/check-unified-display-ddi.py"
python3 "$root/tests/check-display-caps-contract.py"
python3 "$root/tests/check-direct-scanout-v3.py"
python3 "$root/tests/check-mpo-contract.py"
python3 "$root/tests/check-appleagx-shared-core-parity.py"
python3 "$root/tests/check-hardware-backend.py"
python3 "$root/tests/check-paging-ddi.py"
python3 "$root/tests/check-process-root-ddi.py"
python3 "$root/tests/check-memory-stage2.py"
python3 "$root/tests/check-internal-context-ddi.py"
python3 "$root/tests/check-context-info-contract.py"
python3 "$root/tests/check-va-interlock-context.py"
python3 "$root/tests/check-submit-ddi.py"
python3 "$root/tests/check-prior-event-drain.py"
python3 "$root/tests/check-submit-readset.py"
python3 "$root/tests/check-submit-perf-census.py"
python3 "$root/tests/check-submit-fence-dependencies.py"
python3 "$root/tests/check-render-barrier-diagnostics.py"
python3 "$root/tests/check-render-tdr-snapshot.py"
python3 "$root/tests/check-barrier-elision.py"
python3 "$root/tests/check-queue-buffer-lifetime.py"
python3 "$root/tests/check-completion-ddi.py"
python3 "$root/tests/check-tdr-failstop.py"
python3 "$root/tests/check-tdr-entry-persistence.py"
python3 "$root/tests/check-tdr-restart.py"
python3 "$root/tests/check-tdr-inplace-recovery.py"
python3 "$root/tests/check-pnp-warm-restart.py"
python3 "$root/tests/check-ddi-status-contract.py"
python3 "$root/tests/check-escape-ddi.py"

# Kernel-API safety gate. Self-tests first: a guard nobody has seen fail is not
# a guard. Then scans our own sources for the legacy pool family, plain
# MmMapIoSpace (which maps EXECUTABLE on ARM64), and MmMapIoSpaceEx without
# PAGE_READWRITE|PAGE_NOCACHE.
python3 "$root/tests/check-kernel-safety.py" --selftest
python3 "$root/tests/check-kernel-safety.py"

if command -v clang >/dev/null 2>&1; then
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_contract.c" \
        "$root/tests/AgxwContractTests.c" \
        -o "$out/agxw-contract-sanitize"
    "$out/agxw-contract-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_backing_pool.c" \
        "$root/tests/AgxwBackingPoolTests.c" \
        -o "$out/agxw-backing-pool-sanitize"
    "$out/agxw-backing-pool-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/../AppleAgxGpu/cores/kmd-uapi-core" \
        -I "$root/../AppleAgxGpu/cores/agx-time-core" \
        -I "$root/../AppleAgxGpu/src/portable" \
        "$root/../AppleAgxGpu/cores/agx-time-core/agx_time.c" \
        "$root/../AppleAgxGpu/src/portable/agxkmd_t6020_params.c" \
        "$root/tests/AgxwPropertiesTests.c" \
        -o "$out/agxw-properties-sanitize"
    "$out/agxw-properties-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-time-core" \
        "$root/core/agxw_clock.c" \
        "$root/../AppleAgxGpu/cores/agx-time-core/agx_time.c" \
        "$root/tests/AgxwClockTests.c" \
        -o "$out/agxw-clock-sanitize"
    "$out/agxw-clock-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_history.c" \
        "$root/tests/AgxwHistoryTests.c" \
        -o "$out/agxw-history-sanitize"
    "$out/agxw-history-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_paging.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwPagingTests.c" \
        -o "$out/agxw-paging-sanitize"
    "$out/agxw-paging-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_dma_copy.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwDmaCopyTests.c" \
        -o "$out/agxw-dma-copy-sanitize"
    "$out/agxw-dma-copy-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer -pthread \
        -I "$root/core" \
        "$root/core/agxw_cdd_copy.c" \
        "$root/tests/AgxwCddCopyTests.c" \
        -o "$out/agxw-cdd-copy-sanitize"
    "$out/agxw-cdd-copy-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_render.c" \
        "$root/tests/AgxwRenderTests.c" \
        -o "$out/agxw-render-sanitize"
    "$out/agxw-render-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_memory.c" \
        "$root/tests/AgxwMemoryTests.c" \
        -o "$out/agxw-memory-sanitize"
    "$out/agxw-memory-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/../AppleAgxGpu/cores/agx-bo-backing-core" \
        "$root/../AppleAgxGpu/cores/agx-bo-backing-core/agx_bo_backing.c" \
        "$root/../AppleAgxGpu/cores/agx-bo-backing-core/test_agx_bo_backing.c" \
        -o "$out/agxw-bo-backing-sanitize"
    "$out/agxw-bo-backing-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-resource-core" \
        -I "$root/../AppleDisplay" \
        "$root/core/agxw_resources.c" \
        "$root/../AppleAgxGpu/cores/agx-resource-core/agx_resource.c" \
        "$root/../AppleDisplay/AppleDisplayDcpResourceCore.c" \
        "$root/tests/AgxwResourcesTests.c" \
        -o "$out/agxw-resources-sanitize"
    "$out/agxw-resources-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_hardware.c" \
        "$root/tests/AgxwHardwareTests.c" \
        -o "$out/agxw-hardware-sanitize"
    "$out/agxw-hardware-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion \
        -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_lifecycle.c" \
        "$root/tests/AgxwLifecycleTests.c" \
        -o "$out/agxw-lifecycle-sanitize"
    "$out/agxw-lifecycle-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_firmware.c" \
        "$root/tests/AgxwFirmwareTests.c" \
        -o "$out/agxw-firmware-sanitize"
    "$out/agxw-firmware-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_context0.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwContext0Tests.c" \
        -o "$out/agxw-context0-sanitize"
    "$out/agxw-context0-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_kernel_uat.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwKernelUatTests.c" \
        -o "$out/agxw-kernel-uat-sanitize"
    "$out/agxw-kernel-uat-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        -I "$root/../AppleAgxGpu/cores/agx-initdata-core" \
        -I "$root/../AppleAgxGpu/cores/agx-hwdata-iomap-core" \
        -I "$root/../AppleAgxGpu/cores/agx-rtkit-transport-core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_kernel_policy.c" \
        "$root/tests/AgxwKernelPolicyTests.c" \
        -o "$out/agxw-kernel-policy-sanitize"
    "$out/agxw-kernel-policy-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_vm.c" \
        "$root/tests/AgxwVmTests.c" \
        -o "$out/agxw-vm-sanitize"
    "$out/agxw-vm-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_vm.c" \
        "$root/core/agxw_context.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
        "$root/tests/AgxwContextTests.c" \
        -o "$out/agxw-context-sanitize"
    "$out/agxw-context-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_queue.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_heap.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_heap_set.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue_backing.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_buffer_backing.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
        "$root/tests/AgxwQueueTests.c" \
        -o "$out/agxw-queue-sanitize"
    "$out/agxw-queue-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_submit.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submit_plan.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_ring.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
        "$root/tests/AgxwSubmitTests.c" \
        -o "$out/agxw-submit-sanitize"
    "$out/agxw-submit-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_barrier_elision.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_owner.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
        "$root/tests/AgxwBarrierElisionTests.c" \
        -o "$out/agxw-barrier-elision-sanitize"
    "$out/agxw-barrier-elision-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submit_plan.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/test_agx_submission_materialize.c" \
        -o "$out/agxw-attachment-suppression-sanitize"
    "$out/agxw-attachment-suppression-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_completion.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_owner.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_drain.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_completion.c" \
        "$root/tests/AgxwCompletionTests.c" \
        -o "$out/agxw-completion-sanitize"
    "$out/agxw-completion-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_uat_backend.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwUatBackendTests.c" \
        -o "$out/agxw-uat-backend-sanitize"
    "$out/agxw-uat-backend-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_scanout.c" "$root/tests/AgxwScanoutTests.c" \
        -o "$out/agxw-scanout-sanitize"
    "$out/agxw-scanout-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_startmode.c" "$root/tests/AgxwStartModeTests.c" \
        -o "$out/agxw-startmode-sanitize"
    "$out/agxw-startmode-sanitize"

    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_tdr_policy.c" \
        "$root/tests/AgxwTdrPolicyTests.c" \
        -o "$out/agxw-tdr-policy-sanitize"
    "$out/agxw-tdr-policy-sanitize"
fi
