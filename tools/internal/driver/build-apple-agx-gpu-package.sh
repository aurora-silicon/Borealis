#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the AppleAgxGpu package. MakeCat and SignTool
# run in a throwaway WinPE VM so the catalog follows the normal Windows WDK
# signing path. The host only embed-signs the binary before MakeCat hashes it.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleAgxGpu
input_dir=$project_dir/integration/hardware/m2-pro/agx-gpu
driver_build=${AGX_GPU_BUILD_DIR:-$project_dir/build/apple-agx-gpu}
stage=${STAGE_DIR:-$project_dir/build/apple-agx-gpu-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-agx-gpu-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
signtool=$sdk/bin/10.0.26100.0/arm64/signtool.exe

[[ $stage == $project_dir/build/apple-agx-gpu-stage ]] || {
    print -u2 "refusing an unexpected AppleAgxGpu stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-agx-gpu-stage.dmg ]] || {
    print -u2 "refusing an unexpected AppleAgxGpu stage image: $stage_image"; exit 2
}
for required in "$driver_dir/build-macos.sh" "$driver_dir/AppleAgxGpu.cdf" \
    "$input_dir/make-apple-agx-gpu-catalog.cmd" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$signtool" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || {
    print -u2 'missing osslsigncode; set OSSLSIGNCODE to its executable'; exit 2
}
for command_name in hdiutil du; do
    command -v "$command_name" >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done

OUT_DIR="$driver_build" zsh "$driver_dir/build-macos.sh"
for artifact in "$driver_build/AppleAgxGpu.sys" "$driver_build/AppleAgxGpu.pdb" \
    "$driver_build/AppleAgxGpu.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# WinPE cannot run SignTool. Sign the binary before MakeCat hashes it so the
# catalog covers the exact bytes Windows will load.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-agx-gpu-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple T6020 AGX GPU render node' \
    -in "$driver_build/AppleAgxGpu.sys" -out "$sign_dir/AppleAgxGpu.sys" >/dev/null
mv "$sign_dir/AppleAgxGpu.sys" "$driver_build/AppleAgxGpu.sys"
(cd "$driver_build" && shasum -a 256 AppleAgxGpu.sys AppleAgxGpu.pdb \
    AppleAgxGpu.inf > SHA256SUMS.txt)

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/signing" "$stage/results"
cp -f "$driver_build/AppleAgxGpu.sys" "$driver_build/AppleAgxGpu.pdb" \
    "$driver_build/AppleAgxGpu.inf" "$driver_dir/AppleAgxGpu.cdf" \
    "$stage/package/"
cp -f "$input_dir/make-apple-agx-gpu-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
cp -f "$signtool" "$stage/signing/"
cp -f "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer" "$stage/signing/"
print 'Aurora Silicon Apple T6020 AGX GPU WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-AGX-GPU-STAGE.TAG"

stage_mb=$(( $(du -sm "$stage" | awk '{print $1}') + 48 ))
hdiutil create -size "${stage_mb}m" -fs MS-DOS -volname NTASI_AGX \
    -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 'failed to mount AppleAgxGpu catalog stage'; exit 3; }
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
    zsh "$script_dir/make-apple-agx-gpu-catalog-qemu.sh"
cp -f "$stage/package/AppleAgxGpu.cat" "$driver_build/AppleAgxGpu.cat"
(cd "$driver_build" && shasum -a 256 AppleAgxGpu.sys AppleAgxGpu.pdb \
    AppleAgxGpu.inf AppleAgxGpu.cat > SHA256SUMS.txt)
print 'AppleAgxGpu signed package ready:'
print "  $stage/package (AppleAgxGpu, ACPI\\NTAS0023)"
