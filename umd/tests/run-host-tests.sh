#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for the portable cores of the Aurora D3D11 UMD.
#
# Shape matches drivers/AppleDisplay/tests/run-host-tests.sh: each suite is a
# standalone main() compiled with strict warnings and run immediately, then
# re-built and re-run under ASan/UBSan when clang is available.
#
# These cover only the portable seams.  Everything in umd/ddi/ needs the WDK
# headers and a Windows ABI, and is checked at *compile* time instead, by the
# C_ASSERTs in aurora_adapter.c and aurora_devicefuncs.c; umd/build-macos.sh is
# that gate.  See umd/README.md "What cannot be tested yet".

set -eu

here=$(cd "$(dirname "$0")" && pwd)
umd=$(dirname "$here")
core=$umd/core

out=$(mktemp -d "${TMPDIR:-/tmp}/aurora-umd-tests.XXXXXX")
cleanup() { rm -rf "$out"; }
trap cleanup EXIT HUP INT TERM

compiler=${CC:-cc}
sanitizer=${SANITIZER_CC:-clang}

build_and_run() {
    name=$1
    shift
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -I"$core" "$@" -o "$out/$name"
    "$out/$name"
}

build_and_run_sanitized() {
    name=$1
    shift
    "$sanitizer" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I"$core" "$@" -o "$out/$name-san"
    "$out/$name-san"
}

suites() {
    runner=$1

    "$runner" ddi \
        "$core/aurora_umd_ddi.c" \
        "$here/AuroraUmdDdiTests.c"

    "$runner" format \
        "$core/aurora_umd_format.c" \
        "$here/AuroraUmdFormatTests.c"

    "$runner" objsize \
        "$core/aurora_umd_objsize.c" \
        "$here/AuroraUmdObjSizeTests.c"

    "$runner" registration \
        "$core/aurora_umd_registration.c" \
        "$here/AuroraUmdRegistrationTests.c"
}

suites build_and_run

if command -v "$sanitizer" >/dev/null 2>&1; then
    echo "aurora-umd: re-running under ASan/UBSan"
    suites build_and_run_sanitized
else
    echo "aurora-umd: clang not found; skipping sanitizer pass"
fi

# The generated device-function table is part of the source contract, so its
# freshness is checked here too when a WDK is present -- a stale table would
# otherwise only be caught by build-macos.sh.
wdk=${WDK_ROOT:-${AURORA_ASAHI_WORKSPACE:-$HOME/Developer/Asahi/windows-on-apple-silicon}/build/deps/wdk-arm64-26100.6584/package/c}
header=$wdk/Include/10.0.26100.0/um/d3d10umddi.h
if [ -f "$header" ]; then
    python3 "$umd/tools/gen-devicefuncs.py" \
        --header "$header" \
        --output "$umd/ddi/aurora_devicefuncs_gen.inc" --check
    echo "aurora-umd-devicefuncs-generated: OK"
else
    echo "aurora-umd-devicefuncs-generated: SKIP (no WDK at $header)"
fi

# The INF fragment this tree owns must satisfy the same rule the C core
# enforces.  The fragment uses an INF string token, so substitute it before
# checking -- the validator reads a literal value list.
literal=$out/aurora-umd-registration-literal.inf
sed -e 's/%AURORA_UMD_DLL_WOW%/"AuroraD3D11_x86.dll"/g' \
    -e 's/%AURORA_UMD_DLL%/"AuroraD3D11.dll"/g' \
    "$umd/inf/aurora-umd-registration.inc" > "$literal"
python3 "$umd/tools/validate-umd-registration.py" "$literal" \
    --driver-wow AuroraD3D11_x86.dll >/dev/null
echo "aurora-umd-registration-inf: OK"

# The same fragment with one file in both values must be REJECTED: a native
# ARM64 image cannot load into an emulated 32-bit process.
same=$out/aurora-umd-registration-same.inf
sed -e 's/%AURORA_UMD_DLL_WOW%/"AuroraD3D11.dll"/g' \
    -e 's/%AURORA_UMD_DLL%/"AuroraD3D11.dll"/g' \
    "$umd/inf/aurora-umd-registration.inc" > "$same"
if python3 "$umd/tools/validate-umd-registration.py" "$same" \
       --driver-wow AuroraD3D11_x86.dll >/dev/null 2>&1; then
    echo "aurora-umd-registration-wow-distinct: FAIL (same file accepted)"
    exit 1
fi
echo "aurora-umd-registration-wow-distinct: OK"

# Advisory: the miniport's INF is the one that actually ships this value.  It
# is not this tree's file, so a failure here is reported, not fatal.
miniport_inf=$umd/../drivers/AppleAgxWddm/AppleAgxWddm.inx
if [ -f "$miniport_inf" ]; then
    if python3 "$umd/tools/validate-umd-registration.py" "$miniport_inf" \
           --driver AuroraD3D11Triton.dll \
           --driver-wow AuroraD3D11_x86.dll >/dev/null 2>&1; then
        echo "aurora-umd-registration-miniport-inf: OK"
    else
        echo "aurora-umd-registration-miniport-inf: ADVISORY FAIL --"
        echo "  the shipping INF does not register the UMD correctly; run"
        echo "  umd/tools/validate-umd-registration.py $miniport_inf"
    fi
fi

# The vendored Triton units must keep compiling against Aurora's seam.  Needs
# the staged WDK headers, so it is skipped when build-macos.sh has not run.
if [ -d "$umd/../build/aurora-umd/winddk" ]; then
    sh "$umd/tools/build-vendor-check.sh" >/dev/null
    echo "aurora-umd-vendored-triton: OK"
else
    echo "aurora-umd-vendored-triton: SKIP (run umd/build-macos.sh first)"
fi

python3 "$here/test_triton_feature_level_fallback.py"
python3 "$here/test_triton_external_present_contract.py"
python3 "$here/test_triton_mpo_contract.py"
python3 "$here/test_triton_device_callbacks_contract.py"
python3 "$here/test_triton_video_subobject_contract.py"
python3 "$here/test_triton_msaa_contract.py"
python3 "$here/test_triton_alloc_pair_probe_contract.py"
python3 "$here/test_triton_rotate_views_contract.py"
python3 "$here/test_gpu_diag_contract.py"
python3 "$here/test_hybrid_dlist_contract.py"
python3 "$umd/../gpu/dxvk-port/tests/test_worker_sync_contract.py"
python3 "$umd/../gpu/dxvk-port/tests/test_d3d11_signal_submission_contract.py"

echo "aurora-umd host tests: OK"
