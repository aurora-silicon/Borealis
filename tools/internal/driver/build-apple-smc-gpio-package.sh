#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the J414s trackpad reset-GPIO driver chain:
#
#   package/      AppleSmcGpio  (GpioClx miniport, ACPI\NTAS0052 -- the
#                 deployable that serves AppleMtpHid's GpioIo connections)
#   package-smc/  AppleSmc      (standalone SMC diagnostic driver,
#                 ACPI\NTAS0032 -- staged for a future firmware build; the
#                 two ACPI devices are mutually exclusive)
#
# Follows the AppleNvme signing order (tools/stage-apple-nvme-windows.sh):
# the .sys files are Authenticode-signed on the host first, then WinPE's
# makecat hashes the signed binaries into the catalogs, then the catalogs
# themselves are signed (tools/catalog.py apple-smc-gpio).
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
gpio_dir=$project_dir/drivers/AppleSmcGpio
smc_dir=$project_dir/drivers/AppleSmc
input_dir=$project_dir/integration/hardware/m2-pro/smc-gpio
gpio_build=${GPIO_BUILD_DIR:-$project_dir/build/apple-smc-gpio}
smc_build=${SMC_BUILD_DIR:-$project_dir/build/apple-smc}
stage=${STAGE_DIR:-$project_dir/build/apple-smc-gpio-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-smc-gpio-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ $stage == $project_dir/build/apple-smc-gpio-stage ]] || {
    print -u2 "refusing an unexpected SMC GPIO stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-smc-gpio-stage.dmg ]] || {
    print -u2 "refusing an unexpected SMC GPIO stage image: $stage_image"; exit 2
}
for required in "$gpio_dir/build-macos.sh" "$smc_dir/build-macos.sh" \
    "$input_dir/AppleSmcGpio.cdf" "$input_dir/AppleSmc.cdf" \
    "$input_dir/make-apple-smc-gpio-catalog.cmd" \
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

OUT_DIR="$gpio_build" "$gpio_dir/build-macos.sh"
OUT_DIR="$smc_build" "$smc_dir/build-macos.sh"
for artifact in "$gpio_build/AppleSmcGpio.sys" "$gpio_build/AppleSmcGpio.inf" \
    "$smc_build/AppleSmc.sys" "$smc_build/AppleSmc.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# Embed the test signature before catalog generation, exactly like
# stage-apple-nvme-windows.sh: WinPE cannot run SignTool, so the host signs
# and the catalogs then cover the signed bytes.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-smc-gpio-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple SMC GPIO miniport' \
    -in "$gpio_build/AppleSmcGpio.sys" -out "$sign_dir/AppleSmcGpio.sys"
mv "$sign_dir/AppleSmcGpio.sys" "$gpio_build/AppleSmcGpio.sys"
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple SMC diagnostic driver' \
    -in "$smc_build/AppleSmc.sys" -out "$sign_dir/AppleSmc.sys"
mv "$sign_dir/AppleSmc.sys" "$smc_build/AppleSmc.sys"

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/package-smc" "$stage/makecat" "$stage/results"
cp -f "$gpio_build/AppleSmcGpio.sys" "$gpio_build/AppleSmcGpio.inf" \
    "$input_dir/AppleSmcGpio.cdf" "$stage/package/"
cp -f "$smc_build/AppleSmc.sys" "$smc_build/AppleSmc.inf" \
    "$input_dir/AppleSmc.cdf" "$stage/package-smc/"
cp -f "$input_dir/make-apple-smc-gpio-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon Apple SMC GPIO chain WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-SMC-GPIO-STAGE.TAG"

hdiutil create -size 64m -fs MS-DOS -volname NTASI_SMCGPIO -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 "failed to mount SMC GPIO catalog stage"; exit 3; }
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

AURORA_BUILD_ROOT="$project_dir" python3 "$project_dir/tools/catalog.py" apple-smc-gpio
print "Apple SMC GPIO chain signed packages ready:"
print "  $stage/package (AppleSmcGpio, ACPI\\NTAS0052)"
print "  $stage/package-smc (AppleSmc, ACPI\\NTAS0032)"
