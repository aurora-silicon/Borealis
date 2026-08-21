#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build and embed-sign the J414s MCA audio bring-up driver, then stage the
# catalog inputs for the WinPE makecat step.  Follows the AppleDart order:
# the .sys is Authenticode-signed on the host first, then WinPE's makecat
# hashes the signed binary into the catalog.
#
# NOTE: this package cannot make sound, and that is not an accident of
# configuration.  The render path exists and runs, but four independent gates
# stand in front of it and the last one -- NTASI_SPKSAFE_OUTPUT_AUTHORISED --
# is compiled in as 0, which pins every amplifier near -100 dB inside the
# thermal supervisor.  No ACPI property, registry value or IOCTL can change
# that.  Read drivers/AppleMcaAudio/SPEAKER_SAFETY.md section 7 before
# changing it.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleMcaAudio
input_dir=$project_dir/integration/hardware/m2-pro/mca-audio
build=${MCA_AUDIO_BUILD_DIR:-$project_dir/build/apple-mca-audio}
stage=${STAGE_DIR:-$project_dir/build/apple-mca-audio-stage}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ $stage == $project_dir/build/apple-mca-audio-stage ]] || {
    print -u2 "refusing an unexpected AppleMcaAudio stage directory: $stage"; exit 2
}
for required in "$driver_dir/build-macos.sh" \
    "$driver_dir/tests/run-host-tests.sh" \
    "$input_dir/AppleMcaAudio.cdf" \
    "$input_dir/make-apple-mca-audio-catalog.cmd" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }

# The speaker-safety clamp tests gate the package.  A build whose clamps do not
# hold must never reach a machine with speakers attached to it.
sh "$driver_dir/tests/run-host-tests.sh"

OUT_DIR="$build" zsh "$driver_dir/build-macos.sh"
for artifact in "$build/AppleMcaAudio.sys" "$build/AppleMcaAudio.pdb" \
    "$build/AppleMcaAudio.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-apple-mca-audio-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple MCA audio bring-up' \
    -in "$build/AppleMcaAudio.sys" -out "$sign_dir/AppleMcaAudio.sys" >/dev/null
mv "$sign_dir/AppleMcaAudio.sys" "$build/AppleMcaAudio.sys"

rm -rf "$stage"
mkdir -p "$stage/package" "$stage/makecat" "$stage/results"
cp -f "$build/AppleMcaAudio.sys" "$build/AppleMcaAudio.pdb" \
    "$build/AppleMcaAudio.inf" "$input_dir/AppleMcaAudio.cdf" "$stage/package/"
cp -f "$input_dir/make-apple-mca-audio-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon Apple MCA audio catalog stage v1' > "$stage/NTASI-APPLE-MCA-AUDIO-STAGE.TAG"

shasum -a 256 "$build/AppleMcaAudio.sys" "$build/AppleMcaAudio.inf" \
    "$build/AppleMcaAudio.pdb" > "$build/SHA256SUMS.signed.txt"
print "AppleMcaAudio signed package staged at $stage"
cat "$build/SHA256SUMS.signed.txt"
