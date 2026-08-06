#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the J414s display-only driver:
#
#   package/  AppleDisplay  (WDDM 1.2 KMDOD, ACPI\NTAS0070, published by
#             DISP.asl in the Mu tree.  StartType=3 means the package parks
#             demand-start in the Driver Store until PnP sees the device, so
#             the boot display stays BasicDisplay until this driver starts.)
#
# Follows the AppleKbdBacklight signing order (which follows AppleSmcGpio,
# originally stage-apple-nvme-windows.sh): the .sys is Authenticode-signed on
# the host first, then WinPE runs InfVerif and hashes the signed binary into
# the catalog, then the catalog itself is signed
# (make-apple-display-catalog-qemu.sh).
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleDisplay
input_dir=$project_dir/integration/hardware/m2-pro/display
driver_build=${DISPLAY_BUILD_DIR:-$project_dir/build/apple-display}
stage=${STAGE_DIR:-$project_dir/build/apple-display-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-display-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ $stage == $project_dir/build/apple-display-stage ]] || {
    print -u2 "refusing an unexpected display stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-display-stage.dmg ]] || {
    print -u2 "refusing an unexpected display stage image: $stage_image"; exit 2
}
for required in "$driver_dir/build-macos.sh" \
    "$input_dir/AppleDisplay.cdf" \
    "$input_dir/make-apple-display-catalog.cmd" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" \
    "$wdk/tools/10.0.26100.0/ARM64/infverif.exe" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || {
    print -u2 "missing osslsigncode; set OSSLSIGNCODE to its executable"; exit 2
}
for command_name in hdiutil diskutil; do
    command -v "$command_name" >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done

# The portable cores are the only part of this driver that can be proven
# without hardware; refusing to package a tree whose host tests fail keeps
# that guarantee meaningful.
sh "$driver_dir/tests/run-host-tests.sh" >/dev/null
sh "$project_dir/drivers/AppleDcp/tests/run-host-tests.sh" >/dev/null

OUT_DIR="$driver_build" "$driver_dir/build-macos.sh" >/dev/null
for artifact in "$driver_build/AppleDisplay.sys" "$driver_build/AppleDisplay.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-display-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple display-only driver' \
    -in "$driver_build/AppleDisplay.sys" -out "$sign_dir/AppleDisplay.sys"
mv "$sign_dir/AppleDisplay.sys" "$driver_build/AppleDisplay.sys"

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/tools" "$stage/results"
cp -f "$driver_build/AppleDisplay.sys" "$driver_build/AppleDisplay.inf" \
    "$input_dir/AppleDisplay.cdf" "$stage/package/"
cp -f "$input_dir/make-apple-display-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
# InfVerif is a native ARM64 guest tool; the private signing key never leaves
# the host, so the media carries only tools and already-signed binaries.
cp -f "$wdk/tools/10.0.26100.0/ARM64/infverif.exe" "$stage/tools/"
print 'Aurora Silicon Apple display WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-DISPLAY-STAGE.TAG"

hdiutil create -size 96m -fs MS-DOS -volname NTASI_DISP -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 "failed to mount display catalog stage"; exit 3; }
cleanup() {
    diskutil unmountDisk "$device" >/dev/null 2>&1 || true
    diskutil eject "$device" >/dev/null 2>&1 || true
    [[ -d $sign_dir ]] && rm -rf "$sign_dir"
}
trap cleanup EXIT HUP INT TERM
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount/"
/usr/sbin/dot_clean -m "$mount"
sync
cleanup
trap - EXIT HUP INT TERM

STAGE_DIR="$stage" STAGE_IMAGE="$stage_image" zsh "$script_dir/make-apple-display-catalog-qemu.sh"
print "Apple display signed package ready:"
print "  $stage/package (AppleDisplay, ACPI\\NTAS0070)"
