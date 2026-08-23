#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: GPL-2.0-only

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-spi-hid-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    source=$3
    test_source=$4
    shift 4

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/$source" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" protocol AppleSpiProtocol.c AppleSpiProtocolTests.c
build_and_run "$compiler" controller AppleSpiController.c AppleSpiControllerTests.c
build_and_run "$compiler" gpio AppleGpio.c AppleGpioTests.c
build_and_run "$compiler" hid-report AppleHidReport.c AppleHidReportTests.c
build_and_run "$compiler" trackpad-mouse AppleTrackpadMouse.c \
    AppleTrackpadMouseTests.c
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleTrackpadPrecision.c" "$root/AppleHidReport.c" \
    "$root/tests/AppleTrackpadPrecisionTests.c" -o "$out/trackpad-precision"
"$out/trackpad-precision"
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleSpiProtocol.c" "$root/AppleSpiTransport.c" \
    "$root/tests/AppleSpiTransportTests.c" -o "$out/transport"
"$out/transport"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang protocol-sanitize AppleSpiProtocol.c \
        AppleSpiProtocolTests.c -fsanitize=address,undefined
    build_and_run clang controller-sanitize AppleSpiController.c \
        AppleSpiControllerTests.c -fsanitize=address,undefined
    build_and_run clang gpio-sanitize AppleGpio.c AppleGpioTests.c \
        -fsanitize=address,undefined
    build_and_run clang hid-report-sanitize AppleHidReport.c \
        AppleHidReportTests.c -fsanitize=address,undefined
    build_and_run clang trackpad-mouse-sanitize AppleTrackpadMouse.c \
        AppleTrackpadMouseTests.c -fsanitize=address,undefined
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined "$root/AppleTrackpadPrecision.c" \
        "$root/AppleHidReport.c" "$root/tests/AppleTrackpadPrecisionTests.c" \
        -o "$out/trackpad-precision-sanitize"
    "$out/trackpad-precision-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined "$root/AppleSpiProtocol.c" \
        "$root/AppleSpiTransport.c" "$root/tests/AppleSpiTransportTests.c" \
        -o "$out/transport-sanitize"
    "$out/transport-sanitize"
fi
