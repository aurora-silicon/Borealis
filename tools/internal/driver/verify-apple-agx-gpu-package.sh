#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
# Fail-closed verification for a signed AppleAgxGpu package.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
stage=${1:-$project_dir/build/apple-agx-gpu-stage}
manifest=$stage/SHA256SUMS.txt
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
catalog_verifier=$project_dir/integration/hardware/m2-pro/usb-bot/verify-inf-catalog.py
signer_cert=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}/tools/certificates/OEM_Test_Cert_2017.cer

for required in "$manifest" \
    "$stage/package/AppleAgxGpu.inf" "$stage/package/AppleAgxGpu.sys" \
    "$stage/package/AppleAgxGpu.cat" "$catalog_verifier" "$signer_cert"; do
    [[ -f $required ]] || { print -u2 "missing AppleAgxGpu package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing an AppleAgxGpu stage containing a private-key PFX'; exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in package/AppleAgxGpu.inf package/AppleAgxGpu.sys \
    package/AppleAgxGpu.cat; do
    grep -Eq "^[[:xdigit:]]{64}  ./$member$" "$manifest" || {
        print -u2 "SHA256SUMS.txt does not pin $member"; exit 3
    }
done

inf=$stage/package/AppleAgxGpu.inf
grep -Eiq '^[[:space:]]*CatalogFile[[:space:]]*=[[:space:]]*AppleAgxGpu\.cat[[:space:]]*$' "$inf" || {
    print -u2 "$inf does not name AppleAgxGpu.cat"; exit 3
}
grep -Fq 'ACPI\NTAS0023' "$inf" || {
    print -u2 "$inf does not bind ACPI\NTAS0023"; exit 3
}
service_body=$(awk '
    $0 == "[AppleAgxGpu_Service_Inst]" { active = 1; next }
    /^\[/ && active { exit }
    active { print }
' "$inf")
print -r -- "$service_body" | grep -Eiq \
    '^[[:space:]]*StartType[[:space:]]*=[[:space:]]*3[[:space:]]*;' || {
    print -u2 'AppleAgxGpu is not demand-start (StartType=3)'; exit 3
}
print -r -- "$service_body" | grep -Eiq \
    '^[[:space:]]*ErrorControl[[:space:]]*=[[:space:]]*1[[:space:]]*;' || {
    print -u2 'AppleAgxGpu is not ErrorControl=1'; exit 3
}

headers=$($readobj --file-headers --coff-imports "$stage/package/AppleAgxGpu.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* && $headers == *'Name: WDFLDR.SYS'* ]] || {
    print -u2 'AppleAgxGpu PE architecture or KMDF import is invalid'; exit 3
}
python3 "$catalog_verifier" --catalog "$stage/package/AppleAgxGpu.cat" \
    --member "$stage/package/AppleAgxGpu.inf" \
    --allow-additional-members --expected-signer-cert "$signer_cert" >/dev/null

set +e
verify_output=$($signer verify -catalog "$stage/package/AppleAgxGpu.cat" \
    -in "$stage/package/AppleAgxGpu.sys" 2>&1)
set -e
print -r -- "$verify_output" | grep -Fq \
    'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)'
print -r -- "$verify_output" | grep -Fq \
    "File is signed in catalog: $stage/package/AppleAgxGpu.cat"
current_digest=$(print -r -- "$verify_output" | awk \
    '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$verify_output" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'AppleAgxGpu catalog SYS digest verification failed'; exit 4
}

print 'AppleAgxGpu signed package verification: PASS'
(cd "$stage/package" && shasum -a 256 AppleAgxGpu.inf AppleAgxGpu.sys AppleAgxGpu.cat)
