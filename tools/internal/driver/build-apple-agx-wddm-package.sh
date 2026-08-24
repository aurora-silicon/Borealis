#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the AppleAgxWddm package. MakeCat normally runs
# on the Windows ARM64 guest; QEMU WinPE is an explicit emergency fallback for
# times when that guest is unavailable. The host embed-signs every PE before
# MakeCat hashes it, then signs and verifies the completed catalog.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleAgxWddm
input_dir=$project_dir/integration/hardware/m2-pro/agx-wddm
driver_build=${AGX_WDDM_BUILD_DIR:-$project_dir/build/apple-agx-wddm}
# The INF CopyFiles an atomic render bundle: Triton, its renamed DXVK pair,
# and the D3DKMT Honeykrisp ICD. Missing any member either makes SetupAPI reject
# the package or leaves a UMD that loads but cannot render.
umd_build=${AURORA_UMD_BUILD_DIR:-$project_dir/build/aurora-umd}
honeykrisp_build=${HONEYKRISP_D3DKMT_BUILD_DIR:-$project_dir/build/honeykrisp-d3dkmt-windows/arm64}
pinned_render_dir=${AGX_WDDM_PINNED_SIGNED_RENDER_DIR:-}
pinned_triton_sha=${AGX_WDDM_PINNED_TRITON_SHA256:-}
pinned_d3d11_sha=${AGX_WDDM_PINNED_DXVK_D3D11_SHA256:-}
pinned_dxgi_sha=${AGX_WDDM_PINNED_DXVK_DXGI_SHA256:-}
pinned_vulkan_sha=${AGX_WDDM_PINNED_VULKAN_SHA256:-}
pinned_icd_sha=${AGX_WDDM_PINNED_ICD_SHA256:-}
gpu_diag=${AGX_GPU_DIAG:-0}
stage=${STAGE_DIR:-$project_dir/build/apple-agx-wddm-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-agx-wddm-stage.dmg}
catalog_method=${AGX_WDDM_CATALOG_METHOD:-guest}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
signtool=$sdk/bin/10.0.26100.0/arm64/signtool.exe

case $gpu_diag in
    0|1|2) ;;
    *) print -u2 "AGX_GPU_DIAG must be 0, 1, or 2"; exit 2 ;;
esac

[[ $stage == $project_dir/build/apple-agx-wddm-stage ]] || {
    print -u2 "refusing an unexpected AppleAgxWddm stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-agx-wddm-stage.dmg ]] || {
    print -u2 "refusing an unexpected AppleAgxWddm stage image: $stage_image"; exit 2
}
[[ $catalog_method == guest || $catalog_method == qemu ]] || {
    print -u2 'AGX_WDDM_CATALOG_METHOD must be guest or qemu'; exit 2
}
for required in "$driver_dir/build-macos.sh" "$driver_dir/AppleAgxWddm.cdf" \
    "$driver_dir/asahi_d3dkmt_icd.json" \
    "$input_dir/make-apple-agx-wddm-catalog.cmd" \
    "$umd_build/AuroraD3D11Triton.dll" \
    "$umd_build/dxvk_d3d11.dll" "$umd_build/dxvk_dxgi.dll" \
    "$umd_build/TRITON-BUILD-MANIFEST.txt" \
    "$honeykrisp_build/bin/vulkan_asahi.dll" \
    "$honeykrisp_build/icd/asahi_icd.json" \
    "$honeykrisp_build/BUILD-MANIFEST.txt" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$signtool" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer" \
    "$wdk/tools/10.0.26100.0/ARM64/devcon.exe"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
if [[ -n $pinned_render_dir ]]; then
    [[ -n $pinned_triton_sha && -n $pinned_d3d11_sha &&
       -n $pinned_dxgi_sha && -n $pinned_vulkan_sha &&
       -n $pinned_icd_sha ]] || {
        print -u2 'a pinned render stack requires every expected SHA-256 value'
        exit 2
    }
    for pinned_member in AuroraD3D11Triton.dll dxvk_d3d11.dll \
                         dxvk_dxgi.dll vulkan_asahi.dll \
                         asahi_d3dkmt_icd.json; do
        [[ -f $pinned_render_dir/$pinned_member ]] || {
            print -u2 "missing pinned render member: $pinned_render_dir/$pinned_member"
            exit 2
        }
    done
    actual_triton_sha=$(shasum -a 256 "$pinned_render_dir/AuroraD3D11Triton.dll" | awk '{print $1}')
    actual_d3d11_sha=$(shasum -a 256 "$pinned_render_dir/dxvk_d3d11.dll" | awk '{print $1}')
    actual_dxgi_sha=$(shasum -a 256 "$pinned_render_dir/dxvk_dxgi.dll" | awk '{print $1}')
    actual_vulkan_sha=$(shasum -a 256 "$pinned_render_dir/vulkan_asahi.dll" | awk '{print $1}')
    actual_icd_sha=$(shasum -a 256 "$pinned_render_dir/asahi_d3dkmt_icd.json" | awk '{print $1}')
    [[ ${actual_triton_sha:l} == ${pinned_triton_sha:l} &&
       ${actual_d3d11_sha:l} == ${pinned_d3d11_sha:l} &&
       ${actual_dxgi_sha:l} == ${pinned_dxgi_sha:l} &&
       ${actual_vulkan_sha:l} == ${pinned_vulkan_sha:l} &&
       ${actual_icd_sha:l} == ${pinned_icd_sha:l} ]] || {
        print -u2 'pinned render bytes do not match their required SHA-256 values'
        print -u2 "  triton: $actual_triton_sha"
        print -u2 "  d3d11: $actual_d3d11_sha"
        print -u2 "  dxgi : $actual_dxgi_sha"
        print -u2 "  vulkan: $actual_vulkan_sha"
        print -u2 "  icd: $actual_icd_sha"
        exit 2
    }
fi
grep -Fq 'Winsys backend: d3dkmt' "$honeykrisp_build/BUILD-MANIFEST.txt" || {
    print -u2 'Honeykrisp package input is not the D3DKMT winsys build'; exit 2
}
for manifest in "$umd_build/TRITON-BUILD-MANIFEST.txt" \
                "$honeykrisp_build/BUILD-MANIFEST.txt"; do
    grep -Fxq "GPU diagnostics: $gpu_diag" "$manifest" || {
        print -u2 "$manifest does not match requested AGX_GPU_DIAG=$gpu_diag"
        print -u2 'rebuild both UMD and Honeykrisp with the same explicit diagnostic level'
        exit 2
    }
done
grep -Fxq 'MSAA attachment sample counts: 1,2,4' \
    "$honeykrisp_build/BUILD-MANIFEST.txt" || {
    print -u2 'Honeykrisp package input does not satisfy Triton MSAA contract'
    exit 2
}
python3 - "$driver_dir/asahi_d3dkmt_icd.json" \
    "$honeykrisp_build/icd/asahi_icd.json" <<'PYEOF'
import json, pathlib, sys
flat = json.loads(pathlib.Path(sys.argv[1]).read_text())
source = json.loads(pathlib.Path(sys.argv[2]).read_text())
if flat.get("file_format_version") != "1.0.0":
    raise SystemExit("flat ICD manifest has unsupported file_format_version")
icd = flat.get("ICD", {})
if icd.get("library_path") != ".\\vulkan_asahi.dll":
    raise SystemExit("flat ICD manifest must load .\\vulkan_asahi.dll")
if icd.get("library_arch") != "64":
    raise SystemExit("flat ICD manifest must declare library_arch 64")
if icd.get("api_version") != source.get("ICD", {}).get("api_version"):
    raise SystemExit("flat ICD API version differs from Honeykrisp build manifest")
PYEOF
[[ -n $signer && -x $signer ]] || {
    print -u2 'missing osslsigncode; set OSSLSIGNCODE to its executable'; exit 2
}
for command_name in hdiutil du; do
    command -v "$command_name" >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done

OUT_DIR="$driver_build" zsh "$driver_dir/build-macos.sh"
for artifact in "$driver_build/AppleAgxWddm.sys" \
    "$driver_build/AppleAgxWddm.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# WinPE cannot run SignTool. Sign every PE before MakeCat hashes it so the
# catalog covers the exact bytes Windows will load.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-agx-wddm-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple T6020 AGX WDDM render miniport' \
    -in "$driver_build/AppleAgxWddm.sys" -out "$sign_dir/AppleAgxWddm.sys" >/dev/null
mv "$sign_dir/AppleAgxWddm.sys" "$driver_build/AppleAgxWddm.sys"
if [[ -n $pinned_render_dir ]]; then
    # A KMD-only hardware iteration must not silently pick up whatever render
    # binaries happen to be in the component build directories. These files
    # are already signed and digest-pinned, so preserve every byte.
    cp -f "$pinned_render_dir/AuroraD3D11Triton.dll" \
        "$pinned_render_dir/dxvk_d3d11.dll" \
        "$pinned_render_dir/dxvk_dxgi.dll" \
        "$pinned_render_dir/vulkan_asahi.dll" \
        "$pinned_render_dir/asahi_d3dkmt_icd.json" "$driver_build/"
else
    for render_member in AuroraD3D11Triton.dll dxvk_d3d11.dll \
                         dxvk_dxgi.dll; do
        "$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
            -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
            -n 'Aurora Silicon D3D11 render userspace' \
            -in "$umd_build/$render_member" -out "$sign_dir/$render_member" >/dev/null
        mv "$sign_dir/$render_member" "$driver_build/$render_member"
    done
    "$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
        -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
        -n 'Aurora Silicon Honeykrisp D3DKMT Vulkan ICD' \
        -in "$honeykrisp_build/bin/vulkan_asahi.dll" \
        -out "$sign_dir/vulkan_asahi.dll" >/dev/null
    mv "$sign_dir/vulkan_asahi.dll" "$driver_build/vulkan_asahi.dll"
    cp -f "$driver_dir/asahi_d3dkmt_icd.json" \
        "$driver_build/asahi_d3dkmt_icd.json"
fi
(cd "$driver_build" && shasum -a 256 AppleAgxWddm.sys \
    AppleAgxWddm.inf AuroraD3D11Triton.dll dxvk_d3d11.dll dxvk_dxgi.dll \
    vulkan_asahi.dll asahi_d3dkmt_icd.json > SHA256SUMS.txt)

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/signing" "$stage/results"
cp -f "$driver_build/AppleAgxWddm.sys" \
    "$driver_build/AppleAgxWddm.inf" "$driver_dir/AppleAgxWddm.cdf" \
    "$driver_build/AuroraD3D11Triton.dll" \
    "$driver_build/dxvk_d3d11.dll" "$driver_build/dxvk_dxgi.dll" \
    "$driver_build/vulkan_asahi.dll" "$driver_build/asahi_d3dkmt_icd.json" \
    "$stage/package/"

# Fail-closed completeness gate: every file the packaged INF's
# [SourceDisksFiles] names must exist in the package, or pnputil refuses the
# entire package at install time. This is the exact failure the 2026-08-06
# hardware run measured; it must never survive to a target again.
python3 - "$stage/package/AppleAgxWddm.inf" "$stage/package" <<'PYEOF'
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
print("package completeness: every [SourceDisksFiles] member is present")
PYEOF
cp -f "$input_dir/make-apple-agx-wddm-catalog.cmd" "$stage/"
# devcon creates the root-enumerated node the caps probe installs against
# (CAPS-PROBE.md). Staged with the package so the target needs nothing else.
cp -f "$wdk/tools/10.0.26100.0/ARM64/devcon.exe" "$stage/package/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
cp -f "$signtool" "$stage/signing/"
cp -f "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer" "$stage/signing/"
print 'Aurora Silicon Apple T6020 AGX WDDM WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-AGX-WDDM-STAGE.TAG"

stage_mb=$(( $(du -sm "$stage" | awk '{print $1}') + 48 ))
hdiutil create -size "${stage_mb}m" -fs MS-DOS -volname NTASI_AGXW \
    -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
if [[ -z $device || ! -d $mount ]]; then
    print -u2 'failed to mount AppleAgxWddm catalog stage'
    exit 3
fi
cleanup() {
    if [[ -n ${device:-} ]]; then
        hdiutil detach "$device" -force >/dev/null 2>&1 || true
    fi
    [[ -d $sign_dir ]] && rm -rf "$sign_dir"
}
trap cleanup EXIT HUP INT TERM
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount/"
/usr/sbin/dot_clean -m "$mount"
sync
cleanup
device=
trap - EXIT HUP INT TERM

case $catalog_method in
    guest)
        bash "$project_dir/tools/gputriage/make-catalog-on-guest.sh" "$stage"
        rm -rf "$stage/signing"
        (cd "$stage" && find . -type f ! -name SHA256SUMS.txt -print0 | \
            LC_ALL=C sort -z | xargs -0 shasum -a 256) > "$stage/SHA256SUMS.txt"
        "$script_dir/verify-apple-agx-wddm-package.sh" "$stage"
        ;;
    qemu)
        STAGE_DIR="$stage" STAGE_IMAGE="$stage_image" \
            zsh "$script_dir/make-apple-agx-wddm-catalog-qemu.sh"
        ;;
esac
cp -f "$stage/package/AppleAgxWddm.cat" "$driver_build/AppleAgxWddm.cat"
(cd "$driver_build" && shasum -a 256 AppleAgxWddm.sys \
    AppleAgxWddm.inf AppleAgxWddm.cat AuroraD3D11Triton.dll \
    dxvk_d3d11.dll dxvk_dxgi.dll vulkan_asahi.dll \
    asahi_d3dkmt_icd.json > SHA256SUMS.txt)
print 'AppleAgxWddm signed package ready:'
print "  $stage/package (AppleAgxWddm; ACPI\\NTAS0024 and Root\\AppleAgxWddm)"
print ''
print 'Caps probe: see drivers/AppleAgxWddm/CAPS-PROBE.md.'
print 'The package ships AgxwStartMode = 2 (FULL unified GPU/display start).'
print 'Probe mode remains a manual diagnostic setting and is never the default.'
