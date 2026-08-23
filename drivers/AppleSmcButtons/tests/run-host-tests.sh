#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: GPL-2.0-only OR MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-smc-buttons-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    core=$3
    test=$4
    shift 4

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/$core" "$root/tests/$test" -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}

build_and_run "$compiler" smc-buttons-core \
    AppleSmcButtonsCore.c AppleSmcButtonsCoreTests.c
build_and_run "$compiler" smc-buttons-hid \
    AppleSmcButtonsHidCore.c AppleSmcButtonsHidCoreTests.c

if command -v clang >/dev/null 2>&1; then
    build_and_run clang smc-buttons-core-san \
        AppleSmcButtonsCore.c AppleSmcButtonsCoreTests.c \
        -fsanitize=address,undefined
    build_and_run clang smc-buttons-hid-san \
        AppleSmcButtonsHidCore.c AppleSmcButtonsHidCoreTests.c \
        -fsanitize=address,undefined
fi

echo "apple-smc-buttons: host tests OK"
