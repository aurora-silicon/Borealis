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

if command -v clang >/dev/null 2>&1; then
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" \
        "$root/core/agxw_contract.c" \
        "$root/tests/AgxwContractTests.c" \
        -o "$out/agxw-contract-sanitize"
    "$out/agxw-contract-sanitize"
fi
