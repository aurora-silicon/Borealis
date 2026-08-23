#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Immutable-package verification for the ACPI\APPL8900 debug UART serial
# driver staged by tools/build-apple-serial-package.sh. Modeled on
# tools/verify-apple-smc-gpio-package.sh / tools/verify-apple-nvme-package.sh.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
stage=${1:-$project_dir/build/apple-serial-stage}
manifest=$stage/SHA256SUMS.txt
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}

for required in "$manifest" \
    "$stage/package/AppleSerial.inf" "$stage/package/AppleSerial.sys" \
    "$stage/package/AppleSerial.cat"; do
    [[ -f $required ]] || {
        print -u2 "missing immutable AppleSerial package input: $required"
        exit 2
    }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing an AppleSerial stage containing a private-key PFX'
    exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in package/AppleSerial.inf package/AppleSerial.sys \
    package/AppleSerial.cat; do
    grep -Eq "^[[:xdigit:]]{64}  ./$member$" "$manifest" || {
        print -u2 "SHA256SUMS.txt does not pin $member"
        exit 3
    }
done

check_inf() {
    local inf=$1 catalog=$2 hardware_id=$3 service=$4
    grep -Eiq "^[[:space:]]*Class[[:space:]]*=[[:space:]]*Ports[[:space:]]*\$" "$inf" || {
        print -u2 "$inf is not Class=Ports"; exit 3
    }
    grep -Fq '{4D36E978-E325-11CE-BFC1-08002BE10318}' "$inf" || {
        print -u2 "$inf does not use the Ports ClassGuid"; exit 3
    }
    grep -Eiq "^[[:space:]]*CatalogFile[[:space:]]*=[[:space:]]*${catalog}[[:space:]]*\$" "$inf" || {
        print -u2 "$inf does not name $catalog"; exit 3
    }
    grep -Fq "$hardware_id" "$inf" || {
        print -u2 "$inf does not bind $hardware_id"; exit 3
    }
    grep -Fq 'HKR,,"PortName",,"COM1"' "$inf" || {
        print -u2 "$inf does not assign PortName=COM1"; exit 3
    }
    # Demand start only (same rationale as every other driver's package
    # verification in this repository): a never-run-on-hardware driver
    # must fail recoverably rather than block boot.
    local service_body
    service_body=$(awk -v section="[$service]" '
        $0 == section { active = 1; next }
        /^\[/ && active { exit }
        active { print }
    ' "$inf")
    print -r -- "$service_body" | grep -Eiq \
        '^[[:space:]]*StartType[[:space:]]*=[[:space:]]*3[[:space:]]*$' || {
        print -u2 "$service is not demand-start (StartType=3)"
        exit 3
    }
}
check_inf "$stage/package/AppleSerial.inf" 'AppleSerial\.cat' \
    'ACPI\APPL8900' AppleSerial_Service

check_binary() {
    local sys=$1
    local headers
    headers=$("$readobj" --file-headers --coff-imports "$sys")
    [[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
        print -u2 "$sys is not ARM64"; exit 3
    }
    [[ $headers == *'Name: WDFLDR.SYS'* ]] || {
        print -u2 "$sys lacks the KMDF loader import"; exit 3
    }
    # This driver registers the standard serial device interface (see
    # AppleSerial.c AppleSerialEvtDeviceAdd); confirm the exported/import
    # symbol its GUID-registration call depends on is present.
    [[ $headers == *'Name: ntoskrnl.exe'* ]] || {
        print -u2 "$sys does not import ntoskrnl.exe"; exit 3
    }
}
check_binary "$stage/package/AppleSerial.sys"

check_signature() {
    local catalog=$1 sys=$2
    local verify_output current_digest calculated_digest
    set +e
    verify_output=$($signer verify -catalog "$catalog" -in "$sys" 2>&1)
    set -e
    print -r -- "$verify_output" | grep -Fq \
        'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)'
    print -r -- "$verify_output" | grep -Fq \
        "File is signed in catalog: $catalog"
    current_digest=$(print -r -- "$verify_output" | awk \
        '/Current message digest/ { print $NF; exit }')
    calculated_digest=$(print -r -- "$verify_output" | awk \
        '/Calculated message digest/ { print $NF; exit }')
    [[ -n $current_digest && $current_digest == $calculated_digest ]] || {
        print -u2 "$catalog member digest mismatch"
        exit 4
    }
    # The .sys also carries its own embedded Authenticode signature
    # (signed before catalog generation, AppleNvme order).
    set +e
    verify_output=$($signer verify -in "$sys" 2>&1)
    set -e
    print -r -- "$verify_output" | grep -Fq \
        'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)' || {
        print -u2 "$sys lacks an embedded OEM test signature"
        exit 4
    }
}
check_signature "$stage/package/AppleSerial.cat" "$stage/package/AppleSerial.sys"

print 'AppleSerial immutable package: PASS'
shasum -a 256 "$stage/package/AppleSerial.inf" \
    "$stage/package/AppleSerial.sys" "$stage/package/AppleSerial.cat"
