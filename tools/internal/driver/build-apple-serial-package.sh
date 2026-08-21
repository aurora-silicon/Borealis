#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the ACPI\APPL8900 debug UART serial driver:
#
#   package/  AppleSerial (KMDF Class=Ports driver, ACPI\APPL8900)
#
# Follows the AppleNvme signing order (tools/stage-apple-nvme-windows.sh):
# the .sys is Authenticode-signed on the host first, then WinPE's makecat
# hashes the signed binary into the catalog, then the catalog itself is
# signed (tools/catalog.py apple-serial).
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleSerial
input_dir=$project_dir/integration/hardware/m2-pro/serial-uart
driver_build=${SERIAL_BUILD_DIR:-$project_dir/build/apple-serial}
stage=${STAGE_DIR:-$project_dir/build/apple-serial-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-serial-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ $stage == $project_dir/build/apple-serial-stage ]] || {
    print -u2 "refusing an unexpected AppleSerial stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-serial-stage.dmg ]] || {
    print -u2 "refusing an unexpected AppleSerial stage image: $stage_image"; exit 2
}
for required in "$driver_dir/build-macos.sh" "$input_dir/AppleSerial.cdf" \
    "$input_dir/make-apple-serial-catalog.cmd" \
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
for artifact in "$driver_build/AppleSerial.sys" "$driver_build/AppleSerial.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# Embed the test signature before catalog generation, exactly like
# stage-apple-nvme-windows.sh: WinPE cannot run SignTool, so the host signs
# and the catalog then covers the signed bytes.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-serial-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple Silicon debug UART serial driver' \
    -in "$driver_build/AppleSerial.sys" -out "$sign_dir/AppleSerial.sys"
mv "$sign_dir/AppleSerial.sys" "$driver_build/AppleSerial.sys"

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/results"
cp -f "$driver_build/AppleSerial.sys" "$driver_build/AppleSerial.inf" \
    "$input_dir/AppleSerial.cdf" "$stage/package/"
cp -f "$input_dir/make-apple-serial-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon Apple Serial UART WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-SERIAL-STAGE.TAG"

hdiutil create -size 64m -fs MS-DOS -volname NTASI_SERIAL -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 "failed to mount AppleSerial catalog stage"; exit 3; }
cleanup() {
    # hdiutil, NOT diskutil -- see build-apple-display-package.sh for the full
    # rationale. Short version: diskutil unmountDisk/eject HANG INDEFINITELY on
    # this host, `|| true` does not save you because they block rather than
    # fail, and if the hung diskutil is killed the image stays ATTACHED. That
    # is fatal here because the catalog step below runs qemu against
    # $stage_image, which it opens exclusively -- an attached image gives
    # "Failed to lock byte 100" and the .cat is silently never produced.
    if [[ -n $device ]]; then
        hdiutil detach "$device" -force >/dev/null 2>&1 || true
    fi
    [[ -d $sign_dir ]] && rm -rf "$sign_dir"
}
trap cleanup EXIT HUP INT TERM
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount/"
/usr/sbin/dot_clean -m "$mount"
sync
cleanup
trap - EXIT HUP INT TERM

AURORA_BUILD_ROOT="$project_dir" python3 "$project_dir/tools/catalog.py" apple-serial
print "AppleSerial signed package ready:"
print "  $stage/package (AppleSerial, ACPI\\APPL8900)"
