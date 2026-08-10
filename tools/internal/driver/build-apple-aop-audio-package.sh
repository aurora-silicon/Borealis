#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build and embed-sign the J414s AOP microphone-array driver, then stage the
# catalog inputs for the WinPE makecat step.  Follows the AppleDart/AppleMca
# order: the .sys is Authenticode-signed on the host first, then WinPE's
# makecat hashes the signed binary into the catalog.
#
# NOTE: this package publishes a CAPTURE endpoint and nothing else.  There is
# no render path in the binary; see drivers/AppleAopAudio/README.md.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleAopAudio
input_dir=$project_dir/integration/hardware/m2-pro/aop-audio
build=${AOP_AUDIO_BUILD_DIR:-$project_dir/build/apple-aop-audio}
stage=${STAGE_DIR:-$project_dir/build/apple-aop-audio-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-aop-audio-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
signtool=$sdk/bin/10.0.26100.0/arm64/signtool.exe

[[ $stage == $project_dir/build/apple-aop-audio-stage ]] || {
    print -u2 "refusing an unexpected AppleAopAudio stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-aop-audio-stage.dmg ]] || {
    print -u2 "refusing an unexpected AppleAopAudio stage image: $stage_image"; exit 2
}
for required in "$driver_dir/build-macos.sh" \
    "$driver_dir/tests/run-host-tests.sh" \
    "$input_dir/AppleAopAudio.cdf" \
    "$input_dir/make-apple-aop-audio-catalog.cmd" \
    "$input_dir/AOPA.asl" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer" "$signtool"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }

# The four protocol cores gate the package.  Every EPIC wire format, the AFK
# ring arithmetic, the boot decision and the capture plan are host-tested; a
# build whose cores do not agree with the pinned ADT must never reach hardware.
sh "$driver_dir/tests/run-host-tests.sh"

OUT_DIR="$build" zsh "$driver_dir/build-macos.sh"
for artifact in "$build/AppleAopAudio.sys" "$build/AppleAopAudio.pdb" \
    "$build/AppleAopAudio.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-apple-aop-audio-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple AOP microphone array' \
    -in "$build/AppleAopAudio.sys" -out "$sign_dir/AppleAopAudio.sys" >/dev/null
mv "$sign_dir/AppleAopAudio.sys" "$build/AppleAopAudio.sys"

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/signing" "$stage/results"
cp -f "$build/AppleAopAudio.sys" "$build/AppleAopAudio.pdb" \
    "$build/AppleAopAudio.inf" "$input_dir/AppleAopAudio.cdf" "$stage/package/"
cp -f "$input_dir/make-apple-aop-audio-catalog.cmd" "$stage/"
# MakeCat alone leaves the catalog UNSIGNED, and Windows will not accept an
# unsigned catalog -- which is why staging these three is not optional. They
# are scrubbed from the stage before the package is published; the PFX carries
# a private key and verify-apple-aop-audio-package.sh refuses a stage that
# still contains one.
cp -f "$signtool" "$stage/signing/"
cp -f "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer" "$stage/signing/"
[[ -f $input_dir/catalog-startnet.cmd ]] &&
    cp -f "$input_dir/catalog-startnet.cmd" "$stage/"
[[ -f $input_dir/catalog-winpeshl.ini ]] &&
    cp -f "$input_dir/catalog-winpeshl.ini" "$stage/"
# The SSDT source travels with the package: the driver refuses to start when the
# _CRS window order does not match, so shipping them apart invites a mismatch
# nobody notices until PrepareHardware returns a configuration error.
cp -f "$input_dir/AOPA.asl" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon Apple AOP audio catalog stage v1' > "$stage/NTASI-APPLE-AOP-AUDIO-STAGE.TAG"

#
# BUILD AND SIGN THE CATALOG IN A THROWAWAY WinPE VM.
#
# This step used to be missing entirely: the script staged the catalog INPUTS
# and stopped, so `package/` shipped a .sys/.inf/.cdf and no .cat at all. It
# exited 0 while doing it, which is how the gap survived -- a package that
# cannot be installed looked like a successful build. MakeCat and SignTool are
# Windows binaries, so they run in WinPE exactly as the AppleAgxGpu path does;
# the host only embed-signs the .sys beforehand, so the catalog covers the exact
# bytes Windows will load.
#
stage_mb=$(( $(du -sm "$stage" | awk '{print $1}') + 48 ))
hdiutil create -size "${stage_mb}m" -fs MS-DOS -volname NTASI_AOP \
    -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || {
    print -u2 'failed to mount AppleAopAudio catalog stage'; exit 3
}
detach_stage() {
    if [[ -n ${device:-} ]]; then
        hdiutil detach "$device" -force >/dev/null 2>&1 || true
    fi
}
trap 'detach_stage; [[ -d ${sign_dir:-} ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount/"
/usr/sbin/dot_clean -m "$mount"
sync
detach_stage
device=
trap '[[ -d ${sign_dir:-} ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM

STAGE_DIR="$stage" STAGE_IMAGE="$stage_image" \
    zsh "$script_dir/make-apple-aop-audio-catalog-qemu.sh"
cp -f "$stage/package/AppleAopAudio.cat" "$build/AppleAopAudio.cat"

shasum -a 256 "$build/AppleAopAudio.sys" "$build/AppleAopAudio.inf" \
    "$build/AppleAopAudio.cat" \
    "$build/AppleAopAudio.pdb" "$input_dir/AOPA.asl" \
    > "$build/SHA256SUMS.signed.txt"
print "AppleAopAudio signed package staged at $stage"
cat "$build/SHA256SUMS.signed.txt"
