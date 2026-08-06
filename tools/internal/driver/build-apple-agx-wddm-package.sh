#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the AppleAgxWddm package. MakeCat and SignTool
# run in a throwaway WinPE VM so the catalog follows the normal Windows WDK
# signing path. The host only embed-signs the binary before MakeCat hashes it.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleAgxWddm
input_dir=$project_dir/integration/hardware/m2-pro/agx-wddm
driver_build=${AGX_WDDM_BUILD_DIR:-$project_dir/build/apple-agx-wddm}
stage=${STAGE_DIR:-$project_dir/build/apple-agx-wddm-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-agx-wddm-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
signtool=$sdk/bin/10.0.26100.0/arm64/signtool.exe

[[ $stage == $project_dir/build/apple-agx-wddm-stage ]] || {
    print -u2 "refusing an unexpected AppleAgxWddm stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-agx-wddm-stage.dmg ]] || {
    print -u2 "refusing an unexpected AppleAgxWddm stage image: $stage_image"; exit 2
}
for required in "$driver_dir/build-macos.sh" "$driver_dir/AppleAgxWddm.cdf" \
    "$input_dir/make-apple-agx-wddm-catalog.cmd" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$signtool" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer" \
    "$wdk/tools/10.0.26100.0/ARM64/devcon.exe"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || {
    print -u2 'missing osslsigncode; set OSSLSIGNCODE to its executable'; exit 2
}
for command_name in hdiutil du; do
    command -v "$command_name" >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done

OUT_DIR="$driver_build" zsh "$driver_dir/build-macos.sh"
for artifact in "$driver_build/AppleAgxWddm.sys" \
    "$driver_build/AppleAgxWddm.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# WinPE cannot run SignTool. Sign the binary before MakeCat hashes it so the
# catalog covers the exact bytes Windows will load.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-agx-wddm-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple T6020 AGX WDDM render miniport' \
    -in "$driver_build/AppleAgxWddm.sys" -out "$sign_dir/AppleAgxWddm.sys" >/dev/null
mv "$sign_dir/AppleAgxWddm.sys" "$driver_build/AppleAgxWddm.sys"
(cd "$driver_build" && shasum -a 256 AppleAgxWddm.sys \
    AppleAgxWddm.inf > SHA256SUMS.txt)

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/signing" "$stage/results"
cp -f "$driver_build/AppleAgxWddm.sys" \
    "$driver_build/AppleAgxWddm.inf" "$driver_dir/AppleAgxWddm.cdf" \
    "$stage/package/"
cp -f "$input_dir/make-apple-agx-wddm-catalog.cmd" "$stage/"
# devcon creates the root-enumerated node the caps probe installs against
# (CAPS-PROBE.md). Staged with the package so the target needs nothing else.
cp -f "$wdk/tools/10.0.26100.0/ARM64/devcon.exe" "$stage/package/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
cp -f "$signtool" "$stage/signing/"
cp -f "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer" "$stage/signing/"
print 'Aurora Silicon Apple T6020 AGX WDDM WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-AGX-WDDM-STAGE.TAG"

stage_mb=$(( $(du -sm "$stage" | awk '{print $1}') + 48 ))
hdiutil create -size "${stage_mb}m" -fs MS-DOS -volname NTASI_AGXW \
    -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 'failed to mount AppleAgxWddm catalog stage'; exit 3; }
cleanup() {
    if [[ -n ${device:-} ]]; then
        hdiutil detach "$device" -force >/dev/null 2>&1 || true
    fi
    [[ -d $sign_dir ]] && rm -rf "$sign_dir"
}
trap cleanup EXIT HUP INT TERM
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount/"
/usr/sbin/dot_clean -m "$mount"
sync
cleanup
device=
trap - EXIT HUP INT TERM

STAGE_DIR="$stage" STAGE_IMAGE="$stage_image" \
    zsh "$script_dir/make-apple-agx-wddm-catalog-qemu.sh"
cp -f "$stage/package/AppleAgxWddm.cat" "$driver_build/AppleAgxWddm.cat"
(cd "$driver_build" && shasum -a 256 AppleAgxWddm.sys \
    AppleAgxWddm.inf AppleAgxWddm.cat > SHA256SUMS.txt)
print 'AppleAgxWddm signed package ready:'
print "  $stage/package (AppleAgxWddm; ACPI\\NTAS0024 and Root\\AppleAgxWddm)"
print ''
print 'Caps probe: see drivers/AppleAgxWddm/CAPS-PROBE.md.'
print 'The package ships AgxwStartMode = 0 (fail closed); probe mode is enabled'
print 'by hand per boot and is never a packaged default.' 
