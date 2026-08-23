#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-rtkit-tests.XXXXXX")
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
build_and_run "$compiler" asc AppleAscCore.c AppleAscCoreTests.c
build_and_run "$compiler" rtkit AppleRtkitCore.c AppleRtkitCoreTests.c
build_and_run "$compiler" afk AppleAfkCore.c AppleAfkCoreTests.c
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleAscCore.c" "$root/AppleRtkitCore.c" \
    "$root/AppleRtkitRuntimeCore.c" \
    "$root/tests/AppleRtkitRuntimeCoreTests.c" \
    -o "$out/rtkit-runtime"
"$out/rtkit-runtime"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang asc-sanitize AppleAscCore.c AppleAscCoreTests.c \
        -fsanitize=address,undefined
    build_and_run clang rtkit-sanitize AppleRtkitCore.c AppleRtkitCoreTests.c \
        -fsanitize=address,undefined
    build_and_run clang afk-sanitize AppleAfkCore.c AppleAfkCoreTests.c \
        -fsanitize=address,undefined
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/AppleAscCore.c" "$root/AppleRtkitCore.c" \
        "$root/AppleRtkitRuntimeCore.c" \
        "$root/tests/AppleRtkitRuntimeCoreTests.c" \
        -o "$out/rtkit-runtime-sanitize"
    "$out/rtkit-runtime-sanitize"
fi
