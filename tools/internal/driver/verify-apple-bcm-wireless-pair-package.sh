#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Immutable-package verification for the J414s Broadcom wireless pair: the
# AppleBcmWifi WiFiCx transport (package-wifi/) and the AppleBcmBluetooth
# transport (package-bt/) staged by
# tools/build-apple-bcm-wireless-pair-package.sh.  Modeled on
# tools/verify-apple-smc-gpio-package.sh, keeping the J414s BCM4388 PCI-ID
# and MSI-policy pins from tools/verify-apple-bcm-wireless-package.sh (the
# legacy three-driver qcow2 stage verifier).
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
stage=${1:-$project_dir/build/apple-bcm-wireless-pair-stage}
manifest=$stage/SHA256SUMS.txt
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}

for required in "$manifest" \
    "$stage/package-wifi/AppleBcmWifi.inf" "$stage/package-wifi/AppleBcmWifi.sys" \
    "$stage/package-wifi/AppleBcmWifi.cat" \
    "$stage/package-bt/AppleBcmBluetooth.inf" "$stage/package-bt/AppleBcmBluetooth.sys" \
    "$stage/package-bt/AppleBcmBluetooth.cat"; do
    [[ -f $required ]] || {
        print -u2 "missing immutable BCM wireless package input: $required"
        exit 2
    }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing a BCM wireless stage containing a private-key PFX'
    exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in package-wifi/AppleBcmWifi.inf package-wifi/AppleBcmWifi.sys \
    package-wifi/AppleBcmWifi.cat package-bt/AppleBcmBluetooth.inf \
    package-bt/AppleBcmBluetooth.sys package-bt/AppleBcmBluetooth.cat; do
    grep -Eq "^[[:xdigit:]]{64}  ./$member$" "$manifest" || {
        print -u2 "SHA256SUMS.txt does not pin $member"
        exit 3
    }
done

check_inf() {
    local inf=$1 catalog=$2 hardware_id=$3 service=$4
    grep -Eiq "^[[:space:]]*CatalogFile[[:space:]]*=[[:space:]]*${catalog}[[:space:]]*\$" "$inf" || {
        print -u2 "$inf does not name $catalog"; exit 3
    }
    grep -Fq "$hardware_id" "$inf" || {
        print -u2 "$inf does not bind $hardware_id"; exit 3
    }
    # Demand start only: production endpoints may invoke the fail-closed
    # service, but it must never become boot-critical.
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
    print -r -- "$service_body" | grep -Eiq \
        '^[[:space:]]*ErrorControl[[:space:]]*=[[:space:]]*1[[:space:]]*$' || {
        print -u2 "$service is not ErrorControl=1 (normal, boot continues)"
        exit 3
    }
}
check_inf "$stage/package-wifi/AppleBcmWifi.inf" 'AppleBcmWifi\.cat' \
    'PCI\VEN_14E4&DEV_4434&SUBSYS_00011B36' Service_Install
check_inf "$stage/package-bt/AppleBcmBluetooth.inf" 'AppleBcmBluetooth\.cat' \
    'PCI\VEN_14E4&DEV_5F72&SUBSYS_00021B36' Service_Install

# Production IDs use mode zero and no interrupt policy. Only the exact QEMU
# subsystem IDs may enable the synthetic protocol and its one-vector MSI
# policy.
check_transport_split() {
    local inf=$1 physical_id_a=$2 physical_id_b=$3
    local physical_hw synthetic_hw

    grep -Fq "$physical_id_a" "$inf" || {
        print -u2 "$inf does not bind physical ID $physical_id_a"; exit 3
    }
    grep -Fq "$physical_id_b" "$inf" || {
        print -u2 "$inf does not bind physical ID $physical_id_b"; exit 3
    }
    grep -Fq 'HKR,,"SyntheticTransport",0x00010001,0' "$inf" || {
        print -u2 "$inf lacks the fail-closed physical mode"; exit 3
    }
    grep -Fq 'HKR,,"SyntheticTransport",0x00010001,1' "$inf" || {
        print -u2 "$inf lacks the explicit synthetic mode"; exit 3
    }
    physical_hw=$(awk '
        /^\[Physical_Install\.NT\.HW\]$/ { active = 1; next }
        /^\[/ && active { exit }
        active { print }
    ' "$inf")
    synthetic_hw=$(awk '
        /^\[Synthetic_Install\.NT\.HW\]$/ { active = 1; next }
        /^\[/ && active { exit }
        active { print }
    ' "$inf")
    # BOTH transports must now request MSI.
    #
    # This check used to REQUIRE the physical section to have no interrupt
    # policy, because the physical path was gated off and its ISR was
    # deliberately fail-closed -- an MSI would have connected an interrupt that
    # nothing could service. Both drivers now have real, measured ISRs, and the
    # Bluetooth part has no interrupt status/mask/ack register at all (which is
    # why its reference driver refuses line-based interrupts), so MSI is
    # mandatory on the physical path rather than forbidden.
    #
    # The constraint that actually matters -- exactly one message, fixed
    # all-active affinity -- is still enforced below, and is what keeps the
    # stranded-mask race closed.
    [[ $physical_hw == *Device_InterruptPolicy* ]] || {
        print -u2 "$inf does not give the physical path an MSI policy"; exit 3
    }
    [[ $physical_hw == *PhysicalTransportPolicy* ]] || {
        print -u2 "$inf does not select the physical transport path"; exit 3
    }
    [[ $synthetic_hw == *SyntheticTransportPolicy* &&
       $synthetic_hw == *Device_InterruptPolicy* ]] || {
        print -u2 "$inf does not give the synthetic path an MSI policy"; exit 3
    }
    grep -Fq '"MSISupported",0x00010001,1' "$inf" || {
        print -u2 "$inf does not set MSISupported=1"
        exit 3
    }
    grep -Fq '"MessageNumberLimit",0x00010001,1' "$inf" || {
        print -u2 "$inf does not set MessageNumberLimit=1"
        exit 3
    }
    grep -Fq 'Affinity Policy","DevicePolicy",0x00010001,3' "$inf" || {
        print -u2 "$inf does not set interrupt Affinity Policy DevicePolicy=3"
        exit 3
    }
}
check_transport_split "$stage/package-wifi/AppleBcmWifi.inf" \
    'PCI\VEN_14E4&DEV_4433' 'PCI\VEN_14E4&DEV_4434'
check_transport_split "$stage/package-bt/AppleBcmBluetooth.inf" \
    'PCI\VEN_14E4&DEV_5F71' 'PCI\VEN_14E4&DEV_5F72'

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
}
check_binary "$stage/package-wifi/AppleBcmWifi.sys"
check_binary "$stage/package-bt/AppleBcmBluetooth.sys"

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
check_signature "$stage/package-wifi/AppleBcmWifi.cat" "$stage/package-wifi/AppleBcmWifi.sys"
check_signature "$stage/package-bt/AppleBcmBluetooth.cat" "$stage/package-bt/AppleBcmBluetooth.sys"

print 'Apple Broadcom wireless pair immutable packages: PASS'
shasum -a 256 "$stage/package-wifi/AppleBcmWifi.inf" \
    "$stage/package-wifi/AppleBcmWifi.sys" "$stage/package-wifi/AppleBcmWifi.cat" \
    "$stage/package-bt/AppleBcmBluetooth.inf" "$stage/package-bt/AppleBcmBluetooth.sys" \
    "$stage/package-bt/AppleBcmBluetooth.cat"
