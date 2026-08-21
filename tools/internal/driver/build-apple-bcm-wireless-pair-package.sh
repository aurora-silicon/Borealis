#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the J414s Broadcom wireless pair:
#
#   package-wifi/  AppleBcmWifi       (WiFiCx transport, PCI\VEN_14E4&
#                  DEV_4433/4434 -- the J414s carries the BCM4388)
#   package-bt/    AppleBcmBluetooth  (Bluetooth transport, PCI\VEN_14E4&
#                  DEV_5F71/5F72)
#
# The two functions are one physical PCIe module, so they are packaged and
# serviced together.  The current firmware publishes pcie disabled, so both
# drivers install into the Driver Store and match nothing; both are
# demand-start with explicit PCI IDs only, so an absent device means the
# services never load and cannot affect boot.
#
# This is the Driver-Store servicing package for the physical SSD; the
# legacy qcow2 flow (tools/stage-apple-bcm-wireless-windows.sh +
# integration/qemu/wireless) additionally requires a Windows-built
# AppleDart.sys, which is a functional prerequisite once PCIe endpoints
# enumerate but is deliberately not a member here.
#
# Follows the AppleSmcGpio signing order (tools/build-apple-smc-gpio-package.sh,
# originally tools/stage-apple-nvme-windows.sh): the .sys files are
# Authenticode-signed on the host first, then WinPE's makecat hashes the
# signed binaries into the catalogs, then the catalogs themselves are signed
# (tools/catalog.py apple-bcm-wireless-pair).
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
input_dir=$project_dir/integration/hardware/m2-pro/bcm-wireless
wifi_build=${BCM_WIFI_BUILD_DIR:-$project_dir/build/apple-bcm-wifi}
bt_build=${BCM_BT_BUILD_DIR:-$project_dir/build/apple-bcm-bluetooth}
stage=${STAGE_DIR:-$project_dir/build/apple-bcm-wireless-pair-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-bcm-wireless-pair-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ $stage == $project_dir/build/apple-bcm-wireless-pair-stage ]] || {
    print -u2 "refusing an unexpected BCM wireless pair stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-bcm-wireless-pair-stage.dmg ]] || {
    print -u2 "refusing an unexpected BCM wireless pair stage image: $stage_image"; exit 2
}
for required in "$script_dir/build-apple-bcm-wifi-macos.sh" \
    "$script_dir/build-apple-bcm-bluetooth-macos.sh" \
    "$input_dir/AppleBcmWifi.cdf" "$input_dir/AppleBcmBluetooth.cdf" \
    "$input_dir/make-apple-bcm-wireless-catalog.cmd" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" \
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

OUT_DIR="$wifi_build" zsh "$script_dir/build-apple-bcm-wifi-macos.sh"
OUT_DIR="$bt_build" zsh "$script_dir/build-apple-bcm-bluetooth-macos.sh"
for artifact in "$wifi_build/AppleBcmWifi.sys" "$wifi_build/AppleBcmWifi.inf" \
    "$bt_build/AppleBcmBluetooth.sys" "$bt_build/AppleBcmBluetooth.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# Embed the test signature before catalog generation, exactly like
# build-apple-smc-gpio-package.sh: WinPE cannot run SignTool, so the host
# signs and the catalogs then cover the signed bytes.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-bcm-wireless-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple Broadcom Wi-Fi transport' \
    -in "$wifi_build/AppleBcmWifi.sys" -out "$sign_dir/AppleBcmWifi.sys"
mv "$sign_dir/AppleBcmWifi.sys" "$wifi_build/AppleBcmWifi.sys"
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple Broadcom Bluetooth transport' \
    -in "$bt_build/AppleBcmBluetooth.sys" -out "$sign_dir/AppleBcmBluetooth.sys"
mv "$sign_dir/AppleBcmBluetooth.sys" "$bt_build/AppleBcmBluetooth.sys"

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package-wifi" "$stage/package-bt" "$stage/makecat" "$stage/results"
cp -f "$wifi_build/AppleBcmWifi.sys" "$wifi_build/AppleBcmWifi.inf" \
    "$input_dir/AppleBcmWifi.cdf" "$stage/package-wifi/"
cp -f "$bt_build/AppleBcmBluetooth.sys" "$bt_build/AppleBcmBluetooth.inf" \
    "$input_dir/AppleBcmBluetooth.cdf" "$stage/package-bt/"
cp -f "$input_dir/make-apple-bcm-wireless-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon Apple Broadcom wireless pair WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-BCM-WIRELESS-STAGE.TAG"

hdiutil create -size 64m -fs MS-DOS -volname NTASI_BCMW -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 "failed to mount BCM wireless catalog stage"; exit 3; }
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

AURORA_BUILD_ROOT="$project_dir" python3 "$project_dir/tools/catalog.py" apple-bcm-wireless-pair
print "Apple Broadcom wireless pair signed packages ready:"
print "  $stage/package-wifi (AppleBcmWifi, PCI\\VEN_14E4&DEV_4433/4434)"
print "  $stage/package-bt (AppleBcmBluetooth, PCI\\VEN_14E4&DEV_5F71/5F72)"
