#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
# Three levels up: tools/internal/driver -> repo root. This said `..` (one
# level), resolving driver_dir to tools/internal/drivers/... which does not
# exist, so the script failed at its first `sed` and this package had never
# been built. The zsh siblings here use `${script_dir:h:h:h}` and honour
# AURORA_REPO_ROOT; this is the POSIX-sh equivalent.
repo_dir=${AURORA_REPO_ROOT:-$(CDPATH= cd -- "$script_dir/../../.." && pwd)}
driver_dir="$repo_dir/drivers/AppleXhciAffinity"
out=${1:-"$repo_dir/build/apple-xhci-affinity-package"}

mkdir -p "$out"
rm -f "$out/AppleXhciAffinity.inf" "$out/AppleXhciAffinity.cdf" \
    "$out/AppleXhciAffinity.cat" "$out/PACKAGE-STATIC-VALIDATION.json"
sed 's/\$ARCH\$/ARM64/g' "$driver_dir/AppleXhciAffinity.inx" \
    > "$out/AppleXhciAffinity.inf"
cp "$driver_dir/AppleXhciAffinity.cdf" "$out/AppleXhciAffinity.cdf"
python3 "$driver_dir/validate-package.py" \
    --inf "$out/AppleXhciAffinity.inf" \
    --cdf "$out/AppleXhciAffinity.cdf" \
    --package "$out" --json > "$out/PACKAGE-STATIC-VALIDATION.json"

printf 'Apple xHCI affinity extension package: %s\n' "$out"
printf '%s\n' '  INF-only; catalog generation/signing still required before deployment'
