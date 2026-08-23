#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Immutable-package verification for the J414s display-only driver
# (AppleDisplay, ACPI\NTAS0070) staged by build-apple-display-package.sh.
# Modeled on verify-apple-kbd-backlight-package.sh, with the checks that are
# specific to a KMDOD rather than a KMDF driver.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
stage=${1:-$project_dir/build/apple-display-stage}
manifest=$stage/SHA256SUMS.txt
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}

for required in "$manifest" \
    "$stage/package/AppleDisplay.inf" "$stage/package/AppleDisplay.sys" \
    "$stage/package/AppleDisplay.cat"; do
    [[ -f $required ]] || {
        print -u2 "missing immutable display package input: $required"
        exit 2
    }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing a display stage containing a private-key PFX'
    exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in package/AppleDisplay.inf package/AppleDisplay.sys \
    package/AppleDisplay.cat; do
    grep -Eq "^[[:xdigit:]]{64}  ./$member$" "$manifest" || {
        print -u2 "SHA256SUMS.txt does not pin $member"
        exit 3
    }
done

# InfVerif ran in the guest; its log is copied back so a passing package
# carries the evidence rather than the claim.
[[ -f $stage/results/infverif.log ]] || {
    print -u2 'display stage carries no InfVerif log'
    exit 3
}

check_inf() {
    local inf=$1
    grep -Eq '^[[:space:]]*DriverVer[[:space:]]*=[[:space:]]*08/12/2026,0\.5\.6\.0[[:space:]]*$' "$inf" || {
        print -u2 "$inf does not carry the ADST-v4/DCPEP DriverVer 08/12/2026,0.5.6.0"; exit 3
    }
    grep -Eiq '^[[:space:]]*CatalogFile[[:space:]]*=[[:space:]]*AppleDisplay\.cat[[:space:]]*$' "$inf" || {
        print -u2 "$inf does not name AppleDisplay.cat"; exit 3
    }
    grep -Fq 'ACPI\NTAS0070' "$inf" || {
        print -u2 "$inf does not bind ACPI\\NTAS0070"; exit 3
    }
    grep -Eiq '^[[:space:]]*Class[[:space:]]*=[[:space:]]*Display[[:space:]]*$' "$inf" || {
        print -u2 "$inf is not Class=Display"; exit 3
    }
    # PnpLockdown=1 is mandatory for a driver whose binary sits in DriverStore.
    grep -Eiq '^[[:space:]]*PnpLockdown[[:space:]]*=[[:space:]]*1[[:space:]]*$' "$inf" || {
        print -u2 "$inf is not PnpLockdown=1"; exit 3
    }
    local service_body
    service_body=$(awk -v section='[AppleDisplay_Service]' '
        $0 == section { active = 1; next }
        /^\[/ && active { exit }
        active { print }
    ' "$inf")
    # Demand start, ErrorControl normal: the boot display stays BasicDisplay
    # until this driver starts, so a broken package can never cost the working
    # screen. This is the packaged form of the driver's fail-closed rule.
    print -r -- "$service_body" | grep -Eiq \
        '^[[:space:]]*StartType[[:space:]]*=[[:space:]]*3[[:space:]]*$' || {
        print -u2 'AppleDisplay_Service is not demand-start (StartType=3)'
        exit 3
    }
    print -r -- "$service_body" | grep -Eiq \
        '^[[:space:]]*ErrorControl[[:space:]]*=[[:space:]]*1[[:space:]]*$' || {
        print -u2 'AppleDisplay_Service is not ErrorControl=1 (normal, boot continues)'
        exit 3
    }
    # The packaged default must send no DCP messages. A package that shipped
    # EnableDcpTakeover=1 would put an unproven takeover path in front of a
    # working screen.
    grep -Eq '^[[:space:]]*HKR,[[:space:]]*Parameters,[[:space:]]*EnableDcpTakeover,[[:space:]]*0x00010001,[[:space:]]*0[[:space:]]*$' "$inf" || {
        print -u2 'the packaged default does not set EnableDcpTakeover=0'
        exit 3
    }
}
check_inf "$stage/package/AppleDisplay.inf"

check_binary() {
    local sys=$1
    local headers load_config
    headers=$("$readobj" --file-headers --coff-imports "$sys")
    [[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
        print -u2 "$sys is not ARM64"; exit 3
    }
    [[ $headers == *'Name: ntoskrnl.exe'* ]] || {
        print -u2 "$sys lacks the kernel import"; exit 3
    }
    # A KMDOD must NOT import dxgkrnl: displib.lib is a self-contained shim
    # that loads it at runtime. An import would be a link-order regression.
    [[ $headers != *'Name: dxgkrnl.sys'* ]] || {
        print -u2 "$sys imports dxgkrnl directly; the displib shim is bypassed"
        exit 3
    }
    load_config=$("$readobj" --coff-load-config "$sys")
    [[ $load_config == *'SecurityCookie: 0x'* &&
       $load_config != *'SecurityCookie: 0x0'* &&
       $load_config == *CF_INSTRUMENTED* ]] || {
        print -u2 "$sys is missing /GS or Control Flow Guard metadata"; exit 3
    }
    # The displib KMDOD shim and the EDID monitor-HWID path must both be in
    # the image; their absence means the driver would load and do nothing.
    python3 - "$sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
if data.find("\\Device\\DxgKrnl".encode("utf-16-le")) < 0:
    raise SystemExit("missing dxgkrnl loader string; displib KMDOD shim not linked")
if data.find(b"DISPLAY\\") < 0:
    raise SystemExit("missing DISPLAY\\ monitor-HWID prefix; EDID core not linked")
PY
}
check_binary "$stage/package/AppleDisplay.sys"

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
    set +e
    verify_output=$($signer verify -in "$sys" 2>&1)
    set -e
    print -r -- "$verify_output" | grep -Fq \
        'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)' || {
        print -u2 "$sys lacks an embedded OEM test signature"
        exit 4
    }
}
check_signature "$stage/package/AppleDisplay.cat" "$stage/package/AppleDisplay.sys"

print 'Apple display immutable package: PASS'
shasum -a 256 "$stage/package/AppleDisplay.inf" \
    "$stage/package/AppleDisplay.sys" "$stage/package/AppleDisplay.cat"
