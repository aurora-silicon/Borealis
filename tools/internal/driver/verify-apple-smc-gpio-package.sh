#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Immutable-package verification for the J414s trackpad reset-GPIO chain:
# the AppleSmcGpio GpioClx miniport (package/) and the AppleSmc diagnostic
# driver (package-smc/) staged by tools/build-apple-smc-gpio-package.sh.
# Modeled on tools/verify-apple-nvme-package.sh.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
stage=${1:-$project_dir/build/apple-smc-gpio-stage}
manifest=$stage/SHA256SUMS.txt
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}

for required in "$manifest" \
    "$stage/package/AppleSmcGpio.inf" "$stage/package/AppleSmcGpio.sys" \
    "$stage/package/AppleSmcGpio.cat" \
    "$stage/package-smc/AppleSmc.inf" "$stage/package-smc/AppleSmc.sys" \
    "$stage/package-smc/AppleSmc.cat"; do
    [[ -f $required ]] || {
        print -u2 "missing immutable SMC GPIO package input: $required"
        exit 2
    }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing an SMC GPIO stage containing a private-key PFX'
    exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in package/AppleSmcGpio.inf package/AppleSmcGpio.sys \
    package/AppleSmcGpio.cat package-smc/AppleSmc.inf \
    package-smc/AppleSmc.sys package-smc/AppleSmc.cat; do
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
    # Demand start only: a never-run-on-hardware driver must fail
    # recoverably (same rationale as ABG deployment).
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
check_inf "$stage/package/AppleSmcGpio.inf" 'AppleSmcGpio\.cat' \
    'ACPI\NTAS0052' AppleSmcGpio_Service
check_inf "$stage/package-smc/AppleSmc.inf" 'AppleSmc\.cat' \
    'ACPI\NTAS0032' AppleSmc_Service

check_binary() {
    local sys=$1 need_gpioclx=$2
    local headers
    headers=$("$readobj" --file-headers --coff-imports "$sys")
    [[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
        print -u2 "$sys is not ARM64"; exit 3
    }
    [[ $headers == *'Name: WDFLDR.SYS'* ]] || {
        print -u2 "$sys lacks the KMDF loader import"; exit 3
    }
    if (( need_gpioclx )); then
        # GpioClx binds through the KMDF class-bind blob, not a PE import:
        # require the L"GPIOClx" class name and the class-bind walker.
        python3 - "$sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
if data.find("GPIOClx".encode("utf-16-le")) < 0:
    raise SystemExit("missing GPIOClx class-bind name")
if data.find(b"FxGetNextClassBindInfo") < 0:
    raise SystemExit("missing KMDF class-bind walker")
PY
    fi
}
check_binary "$stage/package/AppleSmcGpio.sys" 1
check_binary "$stage/package-smc/AppleSmc.sys" 0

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
check_signature "$stage/package/AppleSmcGpio.cat" "$stage/package/AppleSmcGpio.sys"
check_signature "$stage/package-smc/AppleSmc.cat" "$stage/package-smc/AppleSmc.sys"

print 'Apple SMC GPIO chain immutable packages: PASS'
shasum -a 256 "$stage/package/AppleSmcGpio.inf" \
    "$stage/package/AppleSmcGpio.sys" "$stage/package/AppleSmcGpio.cat" \
    "$stage/package-smc/AppleSmc.inf" "$stage/package-smc/AppleSmc.sys" \
    "$stage/package-smc/AppleSmc.cat"
