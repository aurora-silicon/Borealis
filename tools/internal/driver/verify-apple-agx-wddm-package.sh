#!/bin/zsh
# SPDX-License-Identifier: MIT
# Fail-closed verification for a signed AppleAgxWddm package.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
stage=${1:-$project_dir/build/apple-agx-wddm-stage}
manifest=$stage/SHA256SUMS.txt
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
catalog_verifier=$project_dir/integration/hardware/m2-pro/usb-bot/verify-inf-catalog.py
signer_cert=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}/tools/certificates/OEM_Test_Cert_2017.cer

for required in "$manifest" \
    "$stage/package/AppleAgxWddm.inf" "$stage/package/AppleAgxWddm.sys" \
    "$stage/package/AppleAgxWddm.cat" "$catalog_verifier" "$signer_cert"; do
    [[ -f $required ]] || { print -u2 "missing AppleAgxWddm package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing an AppleAgxWddm stage containing a private-key PFX'; exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in package/AppleAgxWddm.inf package/AppleAgxWddm.sys \
    package/AppleAgxWddm.cat; do
    grep -Eq "^[[:xdigit:]]{64}  ./$member$" "$manifest" || {
        print -u2 "SHA256SUMS.txt does not pin $member"; exit 3
    }
done

inf=$stage/package/AppleAgxWddm.inf
grep -Eiq '^[[:space:]]*CatalogFile[[:space:]]*=[[:space:]]*AppleAgxWddm\.cat[[:space:]]*$' "$inf" || {
    print -u2 "$inf does not name AppleAgxWddm.cat"; exit 3
}
grep -Fq 'ACPI\NTAS0024' "$inf" || {
    print -u2 "$inf does not bind ACPI\NTAS0024"; exit 3
}
# The caps probe (CAPS-PROBE.md) installs against a root-enumerated node, so a
# package without it cannot be probed at all.
grep -Fq 'Root\AppleAgxWddm' "$inf" || {
    print -u2 "$inf does not bind Root\AppleAgxWddm; the caps probe needs it"; exit 3
}
# The packaged start mode must be 0. An adapter that starts but cannot render is
# still an adapter the OS can try to use, so probe mode is enabled by hand per
# boot and must never ship on. Checked HERE as well as at build time because
# this is the last artifact anyone inspects before it reaches the target.
grep -Eq '^HKR,,[[:space:]]*AgxwStartMode,[[:space:]]*%REG_DWORD%,[[:space:]]*0[[:space:]]*$' "$inf" || {
    print -u2 "$inf does not ship AgxwStartMode = 0"; exit 3
}
service_body=$(awk '
    $0 == "[AppleAgxWddm_Service_Inst]" { active = 1; next }
    /^\[/ && active { exit }
    active { print }
' "$inf")
print -r -- "$service_body" | grep -Eiq \
    '^[[:space:]]*StartType[[:space:]]*=[[:space:]]*3[[:space:]]*;' || {
    print -u2 'AppleAgxWddm is not demand-start (StartType=3)'; exit 3
}
print -r -- "$service_body" | grep -Eiq \
    '^[[:space:]]*ErrorControl[[:space:]]*=[[:space:]]*1[[:space:]]*;' || {
    print -u2 'AppleAgxWddm is not ErrorControl=1'; exit 3
}

headers=$($readobj --file-headers --coff-imports "$stage/package/AppleAgxWddm.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 'AppleAgxWddm is not an ARM64 PE'; exit 3
}
# NOT a KMDF import check -- this is a WDDM display miniport, not a KMDF driver,
# so there is no WDFLDR.SYS and looking for one would fail a correct build.
#
# A miniport also does not IMPORT dxgkrnl: displib.lib is a static shim that
# loads it at runtime through \Device\DxgKrnl. So an import-table check cannot
# prove DxgkInitialize linked either -- a driver where it had been dead-stripped
# would pass one. Assert the runtime strings displib emits instead, matching the
# gate in drivers/AppleAgxWddm/build-macos.sh.
python3 - "$stage/package/AppleAgxWddm.sys" <<'PYEOF'
import sys
data = open(sys.argv[1], "rb").read()
for needle in ("\\Device\\DxgKrnl",
               "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\DXGKrnl"):
    if data.find(needle.encode("utf-16-le")) < 0:
        sys.exit(f"AppleAgxWddm did not link displib (missing {needle})")
PYEOF
python3 "$catalog_verifier" --catalog "$stage/package/AppleAgxWddm.cat" \
    --member "$stage/package/AppleAgxWddm.inf" \
    --allow-additional-members --expected-signer-cert "$signer_cert" >/dev/null

set +e
verify_output=$($signer verify -catalog "$stage/package/AppleAgxWddm.cat" \
    -in "$stage/package/AppleAgxWddm.sys" 2>&1)
set -e
print -r -- "$verify_output" | grep -Fq \
    'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)'
print -r -- "$verify_output" | grep -Fq \
    "File is signed in catalog: $stage/package/AppleAgxWddm.cat"
current_digest=$(print -r -- "$verify_output" | awk \
    '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$verify_output" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'AppleAgxWddm catalog SYS digest verification failed'; exit 4
}

print 'AppleAgxWddm signed package verification: PASS'
(cd "$stage/package" && shasum -a 256 AppleAgxWddm.inf AppleAgxWddm.sys AppleAgxWddm.cat)
