#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon}
wdk_cert_dir=${WDK_CERT_DIR:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c/tools/certificates}
input=${INPUT_DLL:-$project_dir/build/qemu-aic2/package/HalExtAppleInterruptController.dll}
output=${OUTPUT_DLL:-$project_dir/build/aic-hal-live-winpe-canary/HalExtAppleInterruptController-test-signed.dll}
signing_time=${SOURCE_DATE_EPOCH:-1785903600}
pfx=$wdk_cert_dir/OEM_HAL_Extension_Test_Cert_2017.pfx
intermediate=$wdk_cert_dir/OEM_Intermediate_Cert_2017.cer
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
for required in "$input" "$pfx" "$intermediate"; do
    [[ -f $required ]] || { print -u2 "missing HAL signing input: $required"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite signed HAL: $output"; exit 2; }

mkdir -p "${output:h}"
temporary_dir=$(mktemp -d "${output:h}/.aic2-sign.XXXXXX")
temporary=$temporary_dir/${output:t}
cleanup() {
    [[ ! -e $temporary ]] || rm -f -- "$temporary"
    rmdir -- "$temporary_dir" >/dev/null 2>&1 || true
}
trap cleanup EXIT

"$signer" sign \
    -pkcs12 "$pfx" -pass '' -ac "$intermediate" -h sha256 \
    -time "$signing_time" \
    -n 'Aurora Silicon Apple AIC2 HAL Extension' \
    -in "$input" -out "$temporary" >/dev/null

verification=$("$signer" verify -in "$temporary" 2>&1 || true)
print -r -- "$verification" | grep -Fq \
    'Subject: CN=Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)' || {
    print -u2 'signed HAL has the wrong embedded signer'; exit 3
}
current_digest=$(print -r -- "$verification" | awk \
    '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$verification" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'signed HAL Authenticode digest mismatch'; exit 3
}

mv -- "$temporary" "$output"
rmdir -- "$temporary_dir"
trap - EXIT
print "Signed AIC2 HAL extension: $output"
shasum -a 256 "$output"
