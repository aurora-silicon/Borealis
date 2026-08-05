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

echo "aurora-umd host tests: OK"
