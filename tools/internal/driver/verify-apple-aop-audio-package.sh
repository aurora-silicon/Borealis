#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
# Fail-closed verification for a signed AppleAopAudio package.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
stage=${1:-$project_dir/build/apple-aop-audio-stage}
manifest=$stage/SHA256SUMS.txt
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
catalog_verifier=$project_dir/integration/hardware/m2-pro/usb-bot/verify-inf-catalog.py
signer_cert=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}/tools/certificates/OEM_Test_Cert_2017.cer

for required in "$manifest" \
    "$stage/package/AppleAopAudio.inf" "$stage/package/AppleAopAudio.sys" \
    "$stage/package/AppleAopAudio.cat" "$catalog_verifier" "$signer_cert"; do
    [[ -f $required ]] || { print -u2 "missing AppleAopAudio package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing an AppleAopAudio stage containing a private-key PFX'; exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in package/AppleAopAudio.inf package/AppleAopAudio.sys \
    package/AppleAopAudio.cat; do
    grep -Eq "^[[:xdigit:]]{64}  ./$member$" "$manifest" || {
        print -u2 "SHA256SUMS.txt does not pin $member"; exit 3
    }
done

inf=$stage/package/AppleAopAudio.inf
grep -Eiq '^[[:space:]]*CatalogFile[[:space:]]*=[[:space:]]*AppleAopAudio\.cat[[:space:]]*$' "$inf" || {
    print -u2 "$inf does not name AppleAopAudio.cat"; exit 3
}
grep -Fq 'ACPI\NTAS0081' "$inf" || {
    print -u2 "$inf does not bind ACPI\NTAS0081"; exit 3
}
service_body=$(awk '
    $0 == "[AppleAopAudio_Service]" { active = 1; next }
    /^\[/ && active { exit }
    active { print }
' "$inf")
print -r -- "$service_body" | grep -Eiq \
    '^[[:space:]]*StartType[[:space:]]*=[[:space:]]*3[[:space:]]*$' || {
    print -u2 'AppleAopAudio is not demand-start (StartType=3)'; exit 3
}
print -r -- "$service_body" | grep -Eiq \
    '^[[:space:]]*ErrorControl[[:space:]]*=[[:space:]]*1[[:space:]]*$' || {
    print -u2 'AppleAopAudio is not ErrorControl=1'; exit 3
}

#
# THE PACKAGE MUST SHIP PROBE-ONLY, AND THE BUILD MUST HAVE BUMPED DriverVer.
#
# BootPolicy 3 (PROBE_ONLY) writes nothing to the AOP. 0 (AUTO) takes the COLD
# path on this machine -- m1n1 measured CPU_CONTROL = 0 on 2026-08-05, so AUTO
# means "patch the bootargs and set CPU_RUN" on a driver that has never run.
# Shipping AUTO by accident turns a read-only first boot into a write, so it is
# refused here rather than left to whoever reads the INF.
#
# Override deliberately for step 2 with AOP_EXPECT_BOOT_POLICY=0.
expect_policy=${AOP_EXPECT_BOOT_POLICY:-3}
grep -Eq "^HKR,,[[:space:]]*BootPolicy,[^,]*,[[:space:]]*${expect_policy}[[:space:]]*$" "$inf" || {
    print -u2 "$inf does not ship BootPolicy = $expect_policy"; exit 3
}
# A literal DriverVer means build-macos.sh did not substitute, and an unchanged
# DriverVer makes pnputil keep the OLD driver-store package -- the failure that
# cost AppleBcmWifi a full debugging round on 2026-07-31.
grep -Eq '^DriverVer = [0-9]{2}/[0-9]{2}/[0-9]{4},[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$' "$inf" || {
    print -u2 "$inf has no generated DriverVer"; exit 3
}
grep -Fq 'DRIVERVER' "$inf" && {
    print -u2 "$inf still contains the DriverVer placeholder"; exit 3
}

headers=$($readobj --file-headers --coff-imports "$stage/package/AppleAopAudio.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* && $headers == *'Name: WDFLDR.SYS'* ]] || {
    print -u2 'AppleAopAudio PE architecture or KMDF import is invalid'; exit 3
}
python3 "$catalog_verifier" --catalog "$stage/package/AppleAopAudio.cat" \
    --member "$stage/package/AppleAopAudio.inf" \
    --allow-additional-members --expected-signer-cert "$signer_cert" >/dev/null

set +e
verify_output=$($signer verify -catalog "$stage/package/AppleAopAudio.cat" \
    -in "$stage/package/AppleAopAudio.sys" 2>&1)
set -e
print -r -- "$verify_output" | grep -Fq \
    'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)'
print -r -- "$verify_output" | grep -Fq \
    "File is signed in catalog: $stage/package/AppleAopAudio.cat"
current_digest=$(print -r -- "$verify_output" | awk \
    '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$verify_output" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'AppleAopAudio catalog SYS digest verification failed'; exit 4
}

print 'AppleAopAudio signed package verification: PASS'
(cd "$stage/package" && shasum -a 256 AppleAopAudio.inf AppleAopAudio.sys AppleAopAudio.cat)
