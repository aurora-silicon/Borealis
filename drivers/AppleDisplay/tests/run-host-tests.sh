#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-display-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
python3 "$root/tests/check-brightness-v1.py"
python3 "$root/tests/check-dcpep-polling-swap-contract.py"
python3 "$root/tests/check-direct-v3-diagnostics.py"
python3 "$root/tests/check-isr-ring-ordering.py"
python3 "$root/tests/check-lifecycle-ownership.py"
python3 "$root/tests/check-refresh-contract.py"
python3 "$root/tests/check-rtkit-platform-irql-contract.py"
python3 "$root/tests/check-vidpn-cofunc-contract.py"
build_and_run "$compiler" brightness \
    "$root/AppleDisplayBrightnessCore.c" \
    "$root/tests/AppleDisplayBrightnessCoreTests.c"
build_and_run "$compiler" cursor \
    "$root/AppleDisplayCursorCore.c" \
    "$root/tests/AppleDisplayCursorCoreTests.c"
build_and_run "$compiler" gpu-interface \
    "$root/tests/AppleDisplayGpuInterfaceTests.c"
build_and_run "$compiler" direct-v3-diagnostics \
    "$root/tests/AppleDisplayDirectV3DiagnosticsTests.c"
build_and_run "$compiler" start-telemetry \
    "$root/tests/AppleDisplayStartTelemetryTests.c"
build_and_run "$compiler" mode-set-rebuild \
    "$root/tests/AppleDisplayModeSetRebuildTests.c"
build_and_run "$compiler" mode-set-census \
    "$root/tests/AppleDisplayModeSetCensusTests.c"
build_and_run "$compiler" mode \
    "$root/AppleDisplayModeCore.c" "$root/tests/AppleDisplayModeCoreTests.c"
build_and_run "$compiler" edid \
    "$root/AppleDisplayModeCore.c" "$root/AppleDisplayEdidCore.c" \
    "$root/tests/AppleDisplayEdidCoreTests.c"
build_and_run "$compiler" present \
    "$root/AppleDisplayModeCore.c" "$root/AppleDisplayPresentCore.c" \
    "$root/tests/AppleDisplayPresentCoreTests.c"
build_and_run "$compiler" dcp-resources \
    "$root/AppleDisplayDcpResourceCore.c" \
    "$root/tests/AppleDisplayDcpResourceCoreTests.c"
build_and_run "$compiler" scanout-map \
    "$root/../AppleDart/AppleDartCore.c" \
    "$root/../AppleDart/AppleDartHandoffCore.c" \
    "$root/AppleDisplayScanoutMapCore.c" \
    "$root/tests/AppleDisplayScanoutMapCoreTests.c"
build_and_run "$compiler" scanout-state \
    "$root/AppleDisplayScanoutStateCore.c" \
    "$root/tests/AppleDisplayScanoutStateCoreTests.c"
build_and_run "$compiler" swap \
    "$root/AppleDisplaySwapCore.c" \
    "$root/tests/AppleDisplaySwapCoreTests.c"
build_and_run "$compiler" transaction \
    "$root/AppleDisplayTransactionCore.c" \
    "$root/tests/AppleDisplayTransactionCoreTests.c"
build_and_run "$compiler" isr \
    "$root/AppleDisplayIsrCore.c" \
    "$root/tests/AppleDisplayIsrCoreTests.c"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang brightness-sanitize \
        "$root/AppleDisplayBrightnessCore.c" \
        "$root/tests/AppleDisplayBrightnessCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang cursor-sanitize \
        "$root/AppleDisplayCursorCore.c" \
        "$root/tests/AppleDisplayCursorCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang gpu-interface-sanitize \
        "$root/tests/AppleDisplayGpuInterfaceTests.c" \
        -fsanitize=address,undefined
    build_and_run clang direct-v3-diagnostics-sanitize \
        "$root/tests/AppleDisplayDirectV3DiagnosticsTests.c" \
        -fsanitize=address,undefined
    build_and_run clang start-telemetry-sanitize \
        "$root/tests/AppleDisplayStartTelemetryTests.c" \
        -fsanitize=address,undefined
    build_and_run clang mode-set-rebuild-sanitize \
        "$root/tests/AppleDisplayModeSetRebuildTests.c" \
        -fsanitize=address,undefined
    build_and_run clang mode-set-census-sanitize \
        "$root/tests/AppleDisplayModeSetCensusTests.c" \
        -fsanitize=address,undefined
    build_and_run clang mode-sanitize \
        "$root/AppleDisplayModeCore.c" "$root/tests/AppleDisplayModeCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang edid-sanitize \
        "$root/AppleDisplayModeCore.c" "$root/AppleDisplayEdidCore.c" \
        "$root/tests/AppleDisplayEdidCoreTests.c" -fsanitize=address,undefined
    build_and_run clang present-sanitize \
        "$root/AppleDisplayModeCore.c" "$root/AppleDisplayPresentCore.c" \
        "$root/tests/AppleDisplayPresentCoreTests.c" -fsanitize=address,undefined
    build_and_run clang dcp-resources-sanitize \
        "$root/AppleDisplayDcpResourceCore.c" \
        "$root/tests/AppleDisplayDcpResourceCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang scanout-map-sanitize \
        "$root/../AppleDart/AppleDartCore.c" \
        "$root/../AppleDart/AppleDartHandoffCore.c" \
        "$root/AppleDisplayScanoutMapCore.c" \
        "$root/tests/AppleDisplayScanoutMapCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang scanout-state-sanitize \
        "$root/AppleDisplayScanoutStateCore.c" \
        "$root/tests/AppleDisplayScanoutStateCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang swap-sanitize \
        "$root/AppleDisplaySwapCore.c" \
        "$root/tests/AppleDisplaySwapCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang transaction-sanitize \
        "$root/AppleDisplayTransactionCore.c" \
        "$root/tests/AppleDisplayTransactionCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang isr-sanitize \
        "$root/AppleDisplayIsrCore.c" \
        "$root/tests/AppleDisplayIsrCoreTests.c" \
        -fsanitize=address,undefined
fi
