#!/usr/bin/env bash
set -euo pipefail
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-wifi-tests.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
"${CC:-clang}" -std=c11 -Wall -Wextra -Werror -O2 -g \
    -fsanitize=address,undefined "$here/../WifiBss.c" "$here/WifiBssTests.c" \
    -o "$out/wifi-bss-tests"
"$out/wifi-bss-tests"
