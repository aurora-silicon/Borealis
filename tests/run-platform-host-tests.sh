#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT

set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
failed=0
count=0

for test_script in "$repo_root"/drivers/Apple*/tests/run-host-tests.sh; do
    driver=${test_script#"$repo_root"/drivers/}
    driver=${driver%%/*}
    count=$((count + 1))

    printf '%-20s ' "$driver"
    if sh "$test_script"; then
        printf 'PASS\n'
    else
        printf 'FAIL\n'
        failed=$((failed + 1))
    fi
done

printf 'platform host tests: %s run, %s failed\n' "$count" "$failed"
test "$failed" -eq 0
