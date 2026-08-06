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

# Page-table translation. -I into AppleAgxGpu's UAT core on purpose: this layer
# translates for that core rather than reimplementing it, and building against
# the real header is what proves the seam.
build_and_run agxw-paging \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_paging.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwPagingTests.c"

build_and_run agxw-scanout \
    "$root/core/agxw_scanout.c" \
    "$root/tests/AgxwScanoutTests.c"

build_and_run agxw-startmode \
    "$root/core/agxw_startmode.c" \
    "$root/tests/AgxwStartModeTests.c"

# INF gate. Catches structurally invalid registry data that is syntactically
# fine -- see the script's header for the REG_MULTI_SZ bug it exists to prevent.
python3 "$root/tests/check-inf-umd-registration.py"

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
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_paging.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwPagingTests.c" \
        -o "$out/agxw-paging-sanitize"
    "$out/agxw-paging-sanitize"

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
fi
