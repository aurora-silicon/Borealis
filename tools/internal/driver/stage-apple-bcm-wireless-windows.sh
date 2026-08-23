#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
stage=${STAGE_DIR:-$project_dir/build/apple-bcm-wireless-stage}
wifi_package=${WIFI_PACKAGE_DIR:-$project_dir/build/apple-bcm-wifi}
bluetooth_package=${BLUETOOTH_PACKAGE_DIR:-$project_dir/build/apple-bcm-bluetooth}
dart_package=${DART_PACKAGE_DIR:-$project_dir/build/apple-dart-stage/package}
wireless=$project_dir/integration/qemu/wireless

# The stage is immutable once assembled; regenerating it must be an explicit
# operator decision, never an accidental overwrite of verified bytes.
if [[ -e $stage ]]; then
    print -u2 "refusing to overwrite existing immutable stage: $stage"
    exit 3
fi

typeset -a required
required=(
    "$wifi_package/AppleBcmWifi.inf"
    "$wifi_package/AppleBcmWifi.sys"
    "$bluetooth_package/AppleBcmBluetooth.inf"
    "$bluetooth_package/AppleBcmBluetooth.sys"
    "$wireless/AppleBcmWifi.cdf"
    "$wireless/AppleBcmBluetooth.cdf"
    "$wireless/make-apple-bcm-wifi-catalog.cmd"
    "$wireless/make-apple-bcm-bluetooth-catalog.cmd"
)
for input in $required; do
    [[ -f $input ]] || { print -u2 "missing staging input: $input"; exit 2; }
done

# AppleDart is a hard member of the wireless package: the BCM4388 PCIe
# endpoints sit behind DART/SART and the package is not deployable without
# the IOMMU driver. tools/build-apple-dart-package.sh produces the signed
# ARM64/KMDF package with a WinPE-generated catalog. Fail closed rather than
# silently staging an unsigned or partial provider package.
for dart_member in AppleDart.inf AppleDart.sys AppleDart.cat; do
    [[ -f $dart_package/$dart_member ]] || {
        print -u2 "missing staging input: $dart_package/$dart_member"
        print -u2 'build the signed AppleDart package with'
        print -u2 'tools/build-apple-dart-package.sh'
        print -u2 "and place AppleDart.inf/.sys/.cat in $dart_package"
        print -u2 '(or point DART_PACKAGE_DIR at them).'
        print -u2 'refusing to assemble a wireless stage without AppleDart'
        exit 2
    }
done

# Deployment media must only ever carry public certificates and signed
# binaries; a private-key PFX anywhere in the inputs is an immediate stop.
for tree in "$wifi_package" "$bluetooth_package" "$dart_package"; do
    if find "$tree" -type f -iname '*.pfx' -print -quit | grep -q .; then
        print -u2 "refusing staging input tree containing a private-key PFX: $tree"
        exit 3
    fi
done

mkdir -p "$stage/package"
cp "$wifi_package/AppleBcmWifi.inf" "$wifi_package/AppleBcmWifi.sys" \
    "$bluetooth_package/AppleBcmBluetooth.inf" \
    "$bluetooth_package/AppleBcmBluetooth.sys" \
    "$dart_package/AppleDart.inf" "$dart_package/AppleDart.sys" \
    "$dart_package/AppleDart.cat" \
    "$wireless/AppleBcmWifi.cdf" "$wireless/AppleBcmBluetooth.cdf" \
    "$stage/package/"
cp "$wireless/make-apple-bcm-wifi-catalog.cmd" \
    "$wireless/make-apple-bcm-bluetooth-catalog.cmd" \
    "$stage/"
print 'NT-for-ASi Apple BCM wireless package stage v1' \
    > "$stage/NTASI-APPLE-BCM-WIRELESS-STAGE.TAG"

find "$stage" -name .DS_Store -delete
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing an AppleBcmWireless stage containing a private-key PFX'
    exit 3
fi

(cd "$stage" && find . -type f ! -name SHA256SUMS.txt -print0 | sort -z | \
    xargs -0 shasum -a 256) > "$stage/SHA256SUMS.txt"

print "AppleBcmWireless Windows stage directory: $stage"
print -r -- 'Catalogs are generated on Windows: make-apple-bcm-wifi-catalog.cmd'
print -r -- 'and make-apple-bcm-bluetooth-catalog.cmd, then re-pin SHA256SUMS.txt.'
cat "$stage/SHA256SUMS.txt"
