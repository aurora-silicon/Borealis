#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-smc-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    test_source=$3
    shift 3

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" smc-core AppleSmcCoreTests.c \
    "$root/AppleSmcCore.c"
build_and_run "$compiler" smc-session AppleSmcSessionCoreTests.c \
    "$root/AppleSmcCore.c" "$root/AppleSmcSessionCore.c" \
    "$root/../AppleRtkit/AppleAscCore.c" "$root/../AppleRtkit/AppleRtkitCore.c"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang smc-core-sanitize AppleSmcCoreTests.c \
        "$root/AppleSmcCore.c" -fsanitize=address,undefined
    build_and_run clang smc-session-sanitize AppleSmcSessionCoreTests.c \
        "$root/AppleSmcCore.c" "$root/AppleSmcSessionCore.c" \
        "$root/../AppleRtkit/AppleAscCore.c" \
        "$root/../AppleRtkit/AppleRtkitCore.c" \
        -fsanitize=address,undefined
fi
