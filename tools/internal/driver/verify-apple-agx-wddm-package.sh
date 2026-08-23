#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
# Fail-closed verification for a signed AppleAgxWddm package.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
stage=${1:-$project_dir/build/apple-agx-wddm-stage}
manifest=$stage/SHA256SUMS.txt
inf=$stage/package/AppleAgxWddm.inf
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
catalog_verifier=$project_dir/integration/hardware/m2-pro/usb-bot/verify-inf-catalog.py
umd_registration_checker=${AURORA_UMD_REGISTRATION_CHECKER:-$project_dir/drivers/AppleAgxWddm/tests/check-inf-umd-registration.py}
signer_cert=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}/tools/certificates/OEM_Test_Cert_2017.cer

for required in "$manifest" \
    "$stage/package/AppleAgxWddm.inf" "$stage/package/AppleAgxWddm.sys" \
    "$stage/package/AppleAgxWddm.cat" \
    "$stage/package/AuroraD3D11Triton.dll" \
    "$stage/package/dxvk_d3d11.dll" "$stage/package/dxvk_dxgi.dll" \
    "$stage/package/vulkan_asahi.dll" \
    "$stage/package/asahi_d3dkmt_icd.json" \
    "$catalog_verifier" "$umd_registration_checker" "$signer_cert"; do
    [[ -f $required ]] || { print -u2 "missing AppleAgxWddm package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
d3d12_umd_present=0
if grep -Eiq '^[[:space:]]*HKR.*,.*UserModeDriverName.*d3d12agx_umd\.dll' "$inf"; then
    d3d12_umd_present=1
    [[ -f $stage/package/d3d12agx_umd.dll ]] || {
        print -u2 'INF registers d3d12agx_umd.dll but the package omits it'; exit 2
    }
fi
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing an AppleAgxWddm stage containing a private-key PFX'; exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in package/AppleAgxWddm.inf package/AppleAgxWddm.sys \
    package/AppleAgxWddm.cat package/AuroraD3D11Triton.dll \
    package/dxvk_d3d11.dll package/dxvk_dxgi.dll \
    package/vulkan_asahi.dll package/asahi_d3dkmt_icd.json; do
    grep -Eq "^[[:xdigit:]]{64}  ./$member$" "$manifest" || {
        print -u2 "SHA256SUMS.txt does not pin $member"; exit 3
    }
done
if (( d3d12_umd_present )); then
    grep -Eq '^[[:xdigit:]]{64}  ./package/d3d12agx_umd\.dll$' "$manifest" || {
        print -u2 'SHA256SUMS.txt does not pin package/d3d12agx_umd.dll'; exit 3
    }
fi

# Completeness: every [SourceDisksFiles] member must exist in the package.
# pnputil stages those files before anything else, so one missing file
# refuses the ENTIRE package -- measured on J414s 2026-08-06 ("The system
# cannot find the file specified"), which silently cost the caps-probe run.
python3 - "$inf" "$stage/package" <<'PYEOF'
import re, sys
from pathlib import Path
inf, package = Path(sys.argv[1]), Path(sys.argv[2])
text = inf.read_text(encoding="utf-8", errors="replace")
m = re.search(r"^\[SourceDisksFiles\]\s*$(.*?)(?=^\[)", text,
              re.MULTILINE | re.DOTALL)
if not m:
    sys.exit("AppleAgxWddm.inf has no [SourceDisksFiles] section")
missing = []
for line in m.group(1).splitlines():
    line = line.split(";", 1)[0].strip()
    if not line or "=" not in line:
        continue
    name = line.split("=", 1)[0].strip()
    if not (package / name).is_file():
        missing.append(name)
if missing:
    sys.exit("package is missing [SourceDisksFiles] members "
             f"{missing}; pnputil would refuse the whole package")
PYEOF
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
# The packaged start mode must be 0 (fail-closed probe) or 2 (FULL start). The
# INF AddReg is re-applied at every boot device-config, so a per-boot hand-arm
# can never win against a baked 0 -- shipping 2 is the only way the driver
# FULL-starts as the active WDDM display adapter. 1 (publish-only, no render) is
# never a valid ship value. Checked HERE as well as at build time because this
# is the last artifact anyone inspects before it reaches the target.
grep -Eq '^HKR,,[[:space:]]*AgxwStartMode,[[:space:]]*%REG_DWORD%,[[:space:]]*[02][[:space:]]*$' "$inf" || {
    print -u2 "$inf does not ship AgxwStartMode = 0 or 2"; exit 3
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
user_pes=(AuroraD3D11Triton.dll dxvk_d3d11.dll dxvk_dxgi.dll vulkan_asahi.dll)
(( d3d12_umd_present )) && user_pes+=(d3d12agx_umd.dll)
for user_pe in $user_pes; do
    user_headers=$($readobj --file-headers "$stage/package/$user_pe")
    [[ $user_headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
        print -u2 "$user_pe is not an ARM64 PE"; exit 3
    }
done
triton_exports=$($readobj --coff-exports "$stage/package/AuroraD3D11Triton.dll")
[[ $triton_exports == *OpenAdapter10_2* ]] || {
    print -u2 'AuroraD3D11Triton.dll does not export OpenAdapter10_2'; exit 3
}
if (( d3d12_umd_present )); then
    d3d12_exports=$($readobj --coff-exports "$stage/package/d3d12agx_umd.dll" | \
        awk '/^[[:space:]]*Name:/ { print $2 }')
    [[ $d3d12_exports == OpenAdapter12 ]] || {
        print -u2 "d3d12agx_umd.dll exports must be exactly OpenAdapter12; got ${(qq)d3d12_exports}"
        exit 3
    }
fi
dxvk_imports=$($readobj --coff-imports "$stage/package/dxvk_d3d11.dll")
[[ $dxvk_imports == *DXVK_DXGI.DLL* ]] || {
    print -u2 'dxvk_d3d11.dll does not import the renamed dxvk_dxgi.dll'; exit 3
}
[[ $dxvk_imports != *$'Name: DXGI.DLL'* ]] || {
    print -u2 'dxvk_d3d11.dll still imports the system dxgi.dll'; exit 3
}
icd_exports=$($readobj --coff-exports "$stage/package/vulkan_asahi.dll")
for symbol in vk_icdGetInstanceProcAddr vk_icdGetPhysicalDeviceProcAddr \
    vk_icdNegotiateLoaderICDInterfaceVersion; do
    [[ $icd_exports == *$symbol* ]] || {
        print -u2 "vulkan_asahi.dll does not export $symbol"; exit 3
    }
done
python3 - "$stage/package/asahi_d3dkmt_icd.json" <<'PYEOF'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
manifest = json.loads(path.read_text(encoding="utf-8"))
if manifest.get("file_format_version") != "1.0.0":
    raise SystemExit("ICD manifest file_format_version is not 1.0.0")
icd = manifest.get("ICD", {})
if icd.get("library_path") != ".\\vulkan_asahi.dll":
    raise SystemExit("ICD manifest does not load the colocated vulkan_asahi.dll")
if icd.get("library_arch") != "64":
    raise SystemExit("ICD manifest is not restricted to the 64-bit library")
api = str(icd.get("api_version", ""))
if not api.startswith("1.4."):
    raise SystemExit(f"ICD manifest does not advertise Vulkan 1.4: {api!r}")
PYEOF
# The packaged INF must satisfy the UMD-registration contract exactly as the
# source .inx does -- including the all-present-or-all-absent WOW rule that
# the 2026-08-06 install failure created.
python3 "$umd_registration_checker" \
    --inf "$inf" >/dev/null || {
    print -u2 'packaged AppleAgxWddm.inf fails the UMD-registration contract'; exit 3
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
python3 "$catalog_verifier" --catalog "$stage/package/AppleAgxWddm.cat" \
    --member "$stage/package/asahi_d3dkmt_icd.json" \
    --allow-additional-members --expected-signer-cert "$signer_cert" >/dev/null

# The UMD DLL is CopyFiles'd into the driver store, so the catalog must cover
# it too (as a PE member, i.e. by authenticode digest), or driver-store
# validation rejects the package. Verify it exactly the way the .sys is
# verified.
catalog_pes=(AppleAgxWddm.sys AuroraD3D11Triton.dll dxvk_d3d11.dll \
    dxvk_dxgi.dll vulkan_asahi.dll)
(( d3d12_umd_present )) && catalog_pes+=(d3d12agx_umd.dll)
for pe_member in $catalog_pes; do
    set +e
    verify_output=$($signer verify -catalog "$stage/package/AppleAgxWddm.cat" \
        -in "$stage/package/$pe_member" 2>&1)
    set -e
    print -r -- "$verify_output" | grep -Fq \
        'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)' || {
        print -u2 "catalog signer check failed for $pe_member"; exit 4
    }
    print -r -- "$verify_output" | grep -Fq \
        "File is signed in catalog: $stage/package/AppleAgxWddm.cat" || {
        print -u2 "$pe_member is not covered by the catalog"; exit 4
    }
    current_digest=$(print -r -- "$verify_output" | awk \
        '/Current message digest/ { print $NF; exit }')
    calculated_digest=$(print -r -- "$verify_output" | awk \
        '/Calculated message digest/ { print $NF; exit }')
    [[ -n $current_digest && $current_digest == $calculated_digest ]] || {
        print -u2 "AppleAgxWddm catalog digest verification failed for $pe_member"; exit 4
    }
done

print 'AppleAgxWddm signed package verification: PASS'
digest_members=(AppleAgxWddm.inf AppleAgxWddm.sys AppleAgxWddm.cat \
    AuroraD3D11Triton.dll dxvk_d3d11.dll dxvk_dxgi.dll vulkan_asahi.dll \
    asahi_d3dkmt_icd.json)
(( d3d12_umd_present )) && digest_members+=(d3d12agx_umd.dll)
(cd "$stage/package" && shasum -a 256 $digest_members)
