#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
stage=${1:-$project_dir/build/apple-dart-stage}
package=$stage/package
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

for member in AppleDart.inf AppleDart.sys AppleDart.cat; do
    [[ -f $package/$member ]] || { print -u2 "missing AppleDart package member: $member"; exit 2; }
done
[[ -f $stage/SHA256SUMS.txt ]] || { print -u2 'missing AppleDart stage manifest'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt)
inf=$(tr -d '\r' < "$package/AppleDart.inf")
[[ $inf == *'CatalogFile = AppleDart.cat'* && \
   $inf == *'ServiceBinary = %13%\AppleDart.sys'* && \
   $inf == *'ACPI\NTAS0011'* ]] || {
    print -u2 'AppleDart INF contract is invalid'; exit 3
}
headers=$("$readobj" --file-headers --coff-imports "$package/AppleDart.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* && $headers == *'Name: WDFLDR.SYS'* ]] || {
    print -u2 'AppleDart PE architecture or KMDF import is invalid'; exit 3
}

set +e
verify_output=$("$signer" verify -catalog "$package/AppleDart.cat" \
    -in "$package/AppleDart.sys" 2>&1)
set -e
print -r -- "$verify_output" | grep -Fq \
    'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)'
print -r -- "$verify_output" | grep -Fq \
    "File is signed in catalog: $package/AppleDart.cat"
current_digest=$(print -r -- "$verify_output" | awk \
    '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$verify_output" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'AppleDart catalog member digest verification failed'; exit 4
}

print 'AppleDart signed package verification: PASS'
shasum -a 256 "$package/AppleDart.inf" "$package/AppleDart.sys" \
    "$package/AppleDart.cat"
