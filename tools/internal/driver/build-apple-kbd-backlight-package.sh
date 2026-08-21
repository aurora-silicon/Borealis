#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the J414s keyboard backlight driver:
#
#   package/  AppleKbdBacklight  (KMDF FPWM driver, ACPI\NTAS0051 -- no
#             current firmware publishes that device, so the package parks
#             demand-start in the Driver Store until a Mu build carrying
#             KBL.asl enumerates the backlight)
#
# Follows the AppleSmcGpio signing order (tools/build-apple-smc-gpio-package.sh,
# originally tools/stage-apple-nvme-windows.sh): the .sys is
# Authenticode-signed on the host first, then WinPE's makecat hashes the
# signed binary into the catalog, then the catalog itself is signed
# (tools/catalog.py apple-kbd-backlight).
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleKbdBacklight
input_dir=$project_dir/integration/hardware/m2-pro/kbd-backlight
driver_build=${KBD_BACKLIGHT_BUILD_DIR:-$project_dir/build/apple-kbd-backlight}
stage=${STAGE_DIR:-$project_dir/build/apple-kbd-backlight-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-kbd-backlight-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ $stage == $project_dir/build/apple-kbd-backlight-stage ]] || {
    print -u2 "refusing an unexpected keyboard backlight stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-kbd-backlight-stage.dmg ]] || {
    print -u2 "refusing an unexpected keyboard backlight stage image: $stage_image"; exit 2
}
for required in "$driver_dir/build-macos.sh" \
    "$input_dir/AppleKbdBacklight.cdf" \
    "$input_dir/make-apple-kbd-backlight-catalog.cmd" \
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

OUT_DIR="$driver_build" "$driver_dir/build-macos.sh"
for artifact in "$driver_build/AppleKbdBacklight.sys" "$driver_build/AppleKbdBacklight.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# Embed the test signature before catalog generation, exactly like
# build-apple-smc-gpio-package.sh: WinPE cannot run SignTool, so the host
# signs and the catalog then covers the signed bytes.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-kbd-backlight-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple keyboard backlight driver' \
    -in "$driver_build/AppleKbdBacklight.sys" -out "$sign_dir/AppleKbdBacklight.sys"
mv "$sign_dir/AppleKbdBacklight.sys" "$driver_build/AppleKbdBacklight.sys"

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/results"
cp -f "$driver_build/AppleKbdBacklight.sys" "$driver_build/AppleKbdBacklight.inf" \
    "$input_dir/AppleKbdBacklight.cdf" "$stage/package/"
cp -f "$input_dir/make-apple-kbd-backlight-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon Apple keyboard backlight WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-KBD-BACKLIGHT-STAGE.TAG"

hdiutil create -size 64m -fs MS-DOS -volname NTASI_KBL -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 "failed to mount keyboard backlight catalog stage"; exit 3; }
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

AURORA_BUILD_ROOT="$project_dir" python3 "$project_dir/tools/catalog.py" apple-kbd-backlight
print "Apple keyboard backlight signed package ready:"
print "  $stage/package (AppleKbdBacklight, ACPI\\NTAS0051)"
