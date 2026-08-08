#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for the Honeykrisp Windows port's D3DKMT winsys.
#
# Shape matches umd/tests/run-host-tests.sh: each suite is a standalone main()
# compiled with strict warnings and run immediately, then re-built and re-run
# under ASan/UBSan when clang is available.
#
# The sources under test live inside a Mesa patch, not in this repository, so
# this script materialises them by extracting the new files straight out of
# patches/0014-winsys-d3dkmt.patch. That needs no Mesa checkout and no
# toolchain: the whole point of agx_d3dkmt_core.{h,c} having no Mesa, no
# Windows and no generated-header dependency is that its rules can be tested
# here, natively, with no GPU and no miniport.
#
# Two suites:
#
#   1. agx_d3dkmt_core -- the four places the AGX and WDDM models genuinely
#      differ (handle spaces, VM_BIND translation, binary-syncobj epochs over
#      monotonic fences, absolute-to-relative timeouts) plus the kernel
#      carve-out in the middle of the user VA window. Linked against
#      drivers/AppleAgxWddm/core/agxw_contract.c so the UMD-side blobs are
#      validated by the same code the miniport runs.
#
#   2. agx_d3dkmt ABI conformance -- CONDITIONAL. Compiles the vendored
#      D3DKMT declarations alongside the REAL Windows SDK headers under the
#      aarch64-w64-mingw32 cross compiler and static_asserts every size and
#      offset pairwise. Needs llvm-mingw and a Windows SDK; skips loudly
#      otherwise.
#
# What CANNOT be tested here, and is honestly out of reach until the miniport
# exists: every actual D3DKMT call. agx_device_d3dkmt.c and agx_sync_d3dkmt.c
# are checked at *compile* time only, by gpu/honeykrisp-port/build-windows.sh.

set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
port=$(dirname "$here")
project_dir=$(dirname "$(dirname "$port")")
wddm_core=${AGXW_CONTRACT_CORE:-$project_dir/drivers/AppleAgxWddm/core}
patch=$port/patches/0014-winsys-d3dkmt.patch

[ -f "$patch" ] || { echo "missing $patch" >&2; exit 2; }
[ -f "$wddm_core/agxw_contract.c" ] || {
    echo "missing AppleAgxWddm contract core at $wddm_core" >&2
    exit 2
}

out=$(mktemp -d "${TMPDIR:-/tmp}/honeykrisp-d3dkmt-tests.XXXXXX")
cleanup() { rm -rf "$out"; }
trap cleanup EXIT HUP INT TERM

# Extract only the new winsys sources. They are pure additions, so `git apply`
# reproduces them into an empty directory with no Mesa tree present. Run with
# the temporary tree as the working directory: `git apply --directory=$out`
# can return success while selecting zero paths because the absolute prefix is
# applied before the --include match (observed on macOS git 2.50), silently
# skipping the entire suite.
mkdir -p "$out/src"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' "$patch"
src=$out/src/asahi/lib
[ -f "$src/agx_d3dkmt_core.c" ] || {
    echo "failed to extract the winsys sources from $patch" >&2
    exit 3
}

compiler=${CC:-cc}
sanitizer=${SANITIZER_CC:-clang}

build_and_run() {
    name=$1
    shift
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Werror \
        -I"$src" -I"$wddm_core" "$@" -o "$out/$name"
    "$out/$name"
}

build_and_run_sanitized() {
    name=$1
    shift
    "$sanitizer" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I"$src" -I"$wddm_core" "$@" -o "$out/$name-san"
    "$out/$name-san"
}

suites() {
    runner=$1

    "$runner" d3dkmt-core \
        "$src/agx_d3dkmt_core.c" \
        "$wddm_core/agxw_contract.c" \
        "$src/agx_d3dkmt_core_tests.c"
}

suites build_and_run

if command -v "$sanitizer" >/dev/null 2>&1; then
    echo "honeykrisp-d3dkmt: re-running under ASan/UBSan"
    suites build_and_run_sanitized
else
    echo "honeykrisp-d3dkmt: clang not found; skipping sanitizer pass"
fi

# ---------------------------------------------------------------------------
# D3DKMT ABI conformance against the real Windows SDK headers.
#
# The three headers are copied into an isolated directory on purpose: the SDK
# also ships its own windows.h/windef.h/minwindef.h, and putting the whole SDK
# include tree on the path would shadow llvm-mingw's and fail to build. In
# isolation, d3dkmthk.h + d3dkmdt.h + d3dukmdt.h compile cleanly against
# mingw's windows.h, which is what makes this check possible on a host with no
# Windows at all.
# ---------------------------------------------------------------------------
toolchains=${TOOLCHAINS:-$HOME/toolchains}
sdk_default=$HOME/Developer/Asahi/windows-on-apple-silicon/build/deps/windows-sdk-cpp-26100.6584/package/c/Include/10.0.26100.0/shared
sdk=${WINDOWS_SDK_SHARED:-$sdk_default}

conformance_ran=0
for triple in aarch64-w64-mingw32 x86_64-w64-mingw32; do
    cxx=$toolchains/llvm-mingw/bin/$triple-clang++
    if [ ! -x "$cxx" ] || [ ! -f "$sdk/d3dkmthk.h" ]; then
        continue
    fi

    iso=$out/sdk-isolated
    mkdir -p "$iso"
    cp "$sdk/d3dkmthk.h" "$sdk/d3dkmdt.h" "$sdk/d3dukmdt.h" "$iso/"

    echo "==> D3DKMT ABI conformance ($triple)"
    "$cxx" -fsyntax-only -std=c++17 -w \
        -I"$iso" -I"$src" -I"$wddm_core" \
        "$src/agx_d3dkmt_conformance.cpp"
    conformance_ran=1
done

if [ "$conformance_ran" = 0 ]; then
    echo "==> SKIPPED: D3DKMT ABI conformance"
    echo "    needs llvm-mingw (TOOLCHAINS=$toolchains) and a Windows SDK"
    echo "    (WINDOWS_SDK_SHARED=$sdk)"
    echo "    The vendored D3DKMT layout in agx_d3dkmt.h is UNVERIFIED in this run."
fi

echo "honeykrisp-d3dkmt host tests: OK"
