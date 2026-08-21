#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
input_dir=$project_dir/integration/hardware/m2-pro/wireless
build=${DART_BUILD_DIR:-$project_dir/build/apple-dart}
stage=${STAGE_DIR:-$project_dir/build/apple-dart-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-dart-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ $stage == $project_dir/build/apple-dart-stage ]] || {
    print -u2 "refusing an unexpected AppleDart stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-dart-stage.dmg ]] || {
    print -u2 "refusing an unexpected AppleDart stage image: $stage_image"; exit 2
}
for required in "$script_dir/build-apple-dart-macos.sh" \
    "$script_dir/tools/catalog.py apple-dart" \
    "$input_dir/AppleDart.cdf" "$input_dir/make-apple-dart-catalog.cmd" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }

OUT_DIR="$build" zsh "$script_dir/build-apple-dart-macos.sh"
for artifact in "$build/AppleDart.sys" "$build/AppleDart.pdb" \
    "$build/AppleDart.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-apple-dart-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple T6020 DART IOMMU' \
    -in "$build/AppleDart.sys" -out "$sign_dir/AppleDart.sys" >/dev/null
mv "$sign_dir/AppleDart.sys" "$build/AppleDart.sys"

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/results"
cp -f "$build/AppleDart.sys" "$build/AppleDart.pdb" \
    "$build/AppleDart.inf" "$input_dir/AppleDart.cdf" "$stage/package/"
cp -f "$input_dir/make-apple-dart-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon Apple T6020 DART catalog stage v1' \
    > "$stage/NTASI-APPLE-DART-STAGE.TAG"

hdiutil create -size 64m -fs MS-DOS -volname NTASI_DART \
    -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 'failed to mount AppleDart catalog stage'; exit 3; }
mounted=1
cleanup() {
    # Detach with hdiutil, NOT diskutil.
    #
    # `diskutil unmountDisk` / `diskutil eject` HANG INDEFINITELY on this host.
    # That is what wedged this very script for 13 minutes on 2026-07-30 and left
    # build/apple-dart-stage without its AppleDart.cat, which then failed the
    # WinPE profile build with "missing sealed AppleDart member". The `|| true`
    # does not save you: these block rather than fail, so the trap never
    # returns; and killing the hung diskutil lets `|| true` swallow it and
    # continue with the image STILL ATTACHED.
    #
    # A still-attached image is fatal for the catalog step, because qemu opens
    # $stage_image exclusively and dies with "Failed to lock byte 100" -- so the
    # catalog is silently never produced and the package ships .inf/.sys with
    # no .cat. hdiutil detach -force works reliably here and is the documented
    # counterpart to the hdiutil attach above. Same fix as
    # build-apple-display-package.sh.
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
mounted=0
trap - EXIT HUP INT TERM

STAGE_DIR="$stage" STAGE_IMAGE="$stage_image" \
    zsh "$script_dir/tools/catalog.py apple-dart"
print "AppleDart signed package ready: $stage/package"
