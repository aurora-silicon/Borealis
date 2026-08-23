#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
pair=${PAIR_STAGE_DIR:-$project_dir/build/apple-bcm-wireless-pair-stage}
dart=${DART_STAGE_DIR:-$project_dir/build/apple-dart-stage}
output=${OUTPUT_DIR:-$project_dir/build/apple-bcm-wireless-full-stage}

[[ $output == $project_dir/build/apple-bcm-wireless-full-stage ]] || {
    print -u2 "refusing an unexpected wireless full-stage directory: $output"; exit 2
}
[[ ! -e $output ]] || {
    print -u2 "refusing to overwrite immutable wireless full stage: $output"; exit 3
}

typeset -a inputs
inputs=(
    "$pair/package-wifi/AppleBcmWifi.inf"
    "$pair/package-wifi/AppleBcmWifi.sys"
    "$pair/package-wifi/AppleBcmWifi.cat"
    "$pair/package-bt/AppleBcmBluetooth.inf"
    "$pair/package-bt/AppleBcmBluetooth.sys"
    "$pair/package-bt/AppleBcmBluetooth.cat"
    "$dart/package/AppleDart.inf"
    "$dart/package/AppleDart.sys"
    "$dart/package/AppleDart.cat"
)
for input in $inputs; do
    [[ -f $input ]] || { print -u2 "missing signed wireless input: $input"; exit 2; }
done
for tree in "$pair" "$dart"; do
    if find "$tree" -type f -iname '*.pfx' -print -quit | grep -q .; then
        print -u2 "refusing input tree containing a private-key PFX: $tree"; exit 3
    fi
done

mkdir -p "$output/package"
cp -f $inputs "$output/package/"
print 'NTASP J414s BCM4388 full signed package v1; hardware endpoints fail closed' \
    > "$output/NTASI-APPLE-BCM-WIRELESS-FULL-STAGE.TAG"
(cd "$output" && find . -type f ! -name SHA256SUMS.txt -print0 | sort -z | \
    xargs -0 shasum -a 256) > "$output/SHA256SUMS.txt"
"$script_dir/verify-apple-bcm-wireless-package.sh" "$output"
print "Full signed wireless package assembled: $output"
