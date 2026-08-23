#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-bcm-common-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    lib_source=$3
    test_source=$4
    shift 4

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -I "$root" "$@" "$root/$lib_source" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" msi-diag AppleBcmMsiDiag.c AppleBcmMsiDiagTests.c
build_and_run "$compiler" ring AppleBcmRing.c AppleBcmRingTests.c

if command -v clang >/dev/null 2>&1; then
    build_and_run clang msi-diag-sanitize AppleBcmMsiDiag.c \
        AppleBcmMsiDiagTests.c -fsanitize=address,undefined
    build_and_run clang ring-sanitize AppleBcmRing.c AppleBcmRingTests.c \
        -fsanitize=address,undefined
fi

echo "AppleBcmCommon host tests: all suites passed"
