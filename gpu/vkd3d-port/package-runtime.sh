#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -euo pipefail

port=${0:A:h}
project_dir=${port:h:h}
build_root=${BUILD_ROOT:-$project_dir/build}
target=${1:-arm64}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
dxil_corpus=${AURORA_DXIL_CORPUS_DIR:-$asahi_root/gpu/dxil-corpus/dxil}
mesa_source=${MESA_SOURCE:?set MESA_SOURCE}
loader_source=${VULKAN_LOADER_SOURCE:?set VULKAN_LOADER_SOURCE}
dxvk_source=${DXVK_SOURCE:?set DXVK_SOURCE}
vkd3d_source=${VKD3D_SOURCE:?set VKD3D_SOURCE}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
catalog_verifier=$project_dir/integration/hardware/m2-pro/usb-bot/verify-inf-catalog.py
signer_cert=$wdk/tools/certificates/OEM_Test_Cert_2017.cer

case $target in
    arm64) probe_suffix=arm64; user_pe_machine=ARM64 ;;
    x64) probe_suffix=x64; user_pe_machine=AMD64 ;;
    *) print -u2 "usage: $0 [arm64|x64]"; exit 2 ;;
esac

[[ -x $readobj ]] || { print -u2 "missing dependency: $readobj"; exit 2; }
[[ -n $signer && -x $signer ]] || {
    print -u2 "missing dependency: osslsigncode"; exit 2
}
[[ -f $catalog_verifier && -f $signer_cert ]] || {
    print -u2 "missing catalog verification inputs"; exit 2
}

# Which Honeykrisp ICD build feeds this bundle.  The default is the AGXKMD
# backend, which is the configuration that has enumerated a physical device on
# hardware.  honeykrisp-d3dkmt-windows is the D3DKMT build (patch 0014); it
# requires a functioning AppleAgxWddm miniport and enumerates nothing without
# one, so it is never the default here.
honeykrisp=$build_root/${HONEYKRISP_COMPONENT:-honeykrisp-windows}/$target
loader=$build_root/vulkan-loader-windows/$target
vkd3d=$build_root/vkd3d-proton-windows/$target
dxgi=$build_root/dxvk-dxgi-windows/$target
kmd=$build_root/apple-agx-gpu
probes=$project_dir/gpu/vkprobe
out=$build_root/j414s-vulkan-vkd3d/$target
bundle_epoch=${SOURCE_DATE_EPOCH:-$(git -C "$project_dir" show -s --format=%ct HEAD)}
bundle_utc=$(date -u -r "$bundle_epoch" +%Y-%m-%dT%H:%M:%SZ)

required=(
    "$honeykrisp/bin/vulkan_asahi.dll"
    "$honeykrisp/icd/asahi_icd.json"
    "$loader/bin/vulkan-1.dll"
    "$vkd3d/bin/d3d12.dll"
    "$vkd3d/bin/d3d12core.dll"
    "$dxgi/bin/dxgi.dll"
    "$kmd/AppleAgxGpu.sys"
    "$kmd/AppleAgxGpu.inf"
    "$kmd/AppleAgxGpu.cat"
    "$kmd/AppleAgxGpu.pdb"
    "$kmd/SHA256SUMS.txt"
    "$probes/vkprobe-$probe_suffix.exe"
    "$probes/icdprobe-$probe_suffix.exe"
    "$probes/d3dprobe-$probe_suffix.exe"
    "$probes/d3dcompute-$probe_suffix.exe"
    "$probes/d3dgolden-$probe_suffix.exe"
    "$honeykrisp/BUILD-MANIFEST.txt"
    "$honeykrisp/SHA256SUMS.txt"
    "$loader/BUILD-MANIFEST.txt"
    "$loader/SHA256SUMS.txt"
    "$vkd3d/BUILD-MANIFEST.txt"
    "$vkd3d/SHA256SUMS.txt"
    "$dxgi/BUILD-MANIFEST.txt"
    "$dxgi/SHA256SUMS.txt"
    "$port/DXIL-SHA256SUMS.txt"
    "$port/run-headless-d3d12.cmd"
    "$port/validate-runtime-bundle.py"
)
dxil_names=(
    01_cs_buffer_add.dxil
    02_cs_groupshared.dxil
    03_cs_wave.dxil
    04_cs_atomics.dxil
    05_vs_passthrough.dxil
    06_ps_solid.dxil
    07_ps_texture.dxil
    08_cs_alu_mix.dxil
)
for shader in "$dxil_names[@]"; do
    required+=("$dxil_corpus/$shader")
done
for file in "$required[@]"; do
    [[ -f $file ]] || { print -u2 "missing bundle input: $file"; exit 2; }
done

verify_component() {
    local component=$1
    (cd "$component" && shasum -a 256 -c SHA256SUMS.txt) >/dev/null || {
        print -u2 "component checksum verification failed: $component"
        exit 3
    }
}

verify_pe_machine() {
    local file=$1
    local machine=$2
    local headers=$($readobj --file-headers "$file")
    [[ $headers == *"IMAGE_FILE_MACHINE_$machine"* ]] || {
        print -u2 "${file:t} has the wrong PE machine; expected $machine"
        exit 3
    }
}

verify_component "$honeykrisp"
verify_component "$loader"
verify_component "$vkd3d"
verify_component "$dxgi"
verify_component "$kmd"
(cd "$dxil_corpus" && shasum -a 256 -c "$port/DXIL-SHA256SUMS.txt") >/dev/null || {
    print -u2 "DXIL corpus does not match the approved signed containers"
    exit 3
}

python3 "$catalog_verifier" --catalog "$kmd/AppleAgxGpu.cat" \
    --member "$kmd/AppleAgxGpu.inf" --allow-additional-members \
    --expected-signer-cert "$signer_cert" >/dev/null || {
        print -u2 "AppleAgxGpu catalog does not cover the exact INF"
        exit 3
    }
set +e
kmd_verify_output=$($signer verify -catalog "$kmd/AppleAgxGpu.cat" \
    -in "$kmd/AppleAgxGpu.sys" 2>&1)
set -e
if ! print -r -- "$kmd_verify_output" | rg -q \
       'Subject: CN=Windows OEM Test Cert 2017 \(TEST ONLY\)' ||
   ! print -r -- "$kmd_verify_output" | rg -Fq \
       "File is signed in catalog: $kmd/AppleAgxGpu.cat"; then
    print -u2 "AppleAgxGpu catalog does not cover the exact SYS"
    exit 3
fi
# osslsigncode reports a non-zero process status for this WDK test chain on
# macOS because the private OEM root is intentionally absent from the system
# trust store.  The checks above pin the expected leaf identity and catalog
# membership; the digest equality below pins the exact SYS.  INF membership
# and the same leaf certificate are independently parsed by the catalog
# verifier above, so treating the unrelated trust-store status as fatal would
# reject every correctly test-signed offline package.
kmd_current_digest=$(print -r -- "$kmd_verify_output" |
    awk '/Current message digest/ { print $NF; exit }')
kmd_calculated_digest=$(print -r -- "$kmd_verify_output" |
    awk '/Calculated message digest/ { print $NF; exit }')
[[ -n $kmd_current_digest &&
   $kmd_current_digest == $kmd_calculated_digest ]] || {
    print -u2 "AppleAgxGpu catalog SYS digest mismatch"
    exit 3
}

for file in \
    "$honeykrisp/bin/vulkan_asahi.dll" \
    "$loader/bin/vulkan-1.dll" \
    "$vkd3d/bin/d3d12.dll" \
    "$vkd3d/bin/d3d12core.dll" \
    "$dxgi/bin/dxgi.dll" \
    "$probes/vkprobe-$probe_suffix.exe" \
    "$probes/icdprobe-$probe_suffix.exe" \
    "$probes/d3dprobe-$probe_suffix.exe" \
    "$probes/d3dcompute-$probe_suffix.exe" \
    "$probes/d3dgolden-$probe_suffix.exe"; do
    verify_pe_machine "$file" "$user_pe_machine"
done
# The Windows-on-ARM kernel remains native ARM64 even when the user-mode
# Vulkan/D3D stack is x64 and runs under emulation.
verify_pe_machine "$kmd/AppleAgxGpu.sys" ARM64

case $out in
    "$build_root"/j414s-vulkan-vkd3d/arm64|\
    "$build_root"/j414s-vulkan-vkd3d/x64)
        rm -rf -- "$out"
        ;;
    *)
        print -u2 "refusing to replace unexpected bundle path: $out"
        exit 3
        ;;
esac
mkdir -p "$out/bin" "$out/icd" "$out/driver" "$out/symbols" \
    "$out/manifests" "$out/licenses" "$out/shaders" "$out/golden"
cp "$honeykrisp/bin/vulkan_asahi.dll" "$out/bin/"
cp "$loader/bin/vulkan-1.dll" "$out/bin/"
cp "$vkd3d/bin/d3d12.dll" "$vkd3d/bin/d3d12core.dll" "$out/bin/"
cp "$dxgi/bin/dxgi.dll" "$out/bin/"
cp "$probes/vkprobe-$probe_suffix.exe" "$out/bin/"
cp "$probes/icdprobe-$probe_suffix.exe" "$out/bin/"
cp "$probes/d3dprobe-$probe_suffix.exe" "$out/bin/"
cp "$probes/d3dcompute-$probe_suffix.exe" "$out/bin/"
cp "$probes/d3dgolden-$probe_suffix.exe" "$out/bin/"
for shader in "$dxil_names[@]"; do
    cp "$dxil_corpus/$shader" "$out/shaders/"
done
cp "$project_dir/gpu/dxil-corpus/golden"/*.golden "$out/golden/"
cp "$port/run-headless-d3d12.cmd" "$out/"
cp "$honeykrisp/icd/asahi_icd.json" "$out/icd/"
cp "$kmd/AppleAgxGpu.sys" "$kmd/AppleAgxGpu.inf" "$kmd/AppleAgxGpu.cat" \
    "$kmd/AppleAgxGpu.pdb" \
    "$out/driver/"
cp "$honeykrisp/symbols/vulkan_asahi.unstripped.dll" "$out/symbols/"
cp "$loader/symbols/vulkan-1.unstripped.dll" "$out/symbols/"
cp "$vkd3d/symbols/d3d12.unstripped.dll" \
    "$vkd3d/symbols/d3d12core.unstripped.dll" "$out/symbols/"
cp "$dxgi/symbols/dxgi.unstripped.dll" "$out/symbols/"
cp "$honeykrisp/BUILD-MANIFEST.txt" "$out/manifests/honeykrisp.txt"
cp "$loader/BUILD-MANIFEST.txt" "$out/manifests/vulkan-loader.txt"
cp "$vkd3d/BUILD-MANIFEST.txt" "$out/manifests/vkd3d-proton.txt"
cp "$dxgi/BUILD-MANIFEST.txt" "$out/manifests/dxvk-dxgi.txt"
cp "$port/DXIL-SHA256SUMS.txt" "$out/manifests/dxil-corpus.sha256"
cp "$port/RUNTIME-BUNDLE.md" "$out/README.md"

cp "$project_dir/LICENSES.md" "$out/licenses/project-LICENSES.md"
cp "$mesa_source/docs/license.rst" \
    "$out/licenses/Mesa-license.rst"
cp "$loader_source/LICENSE.txt" \
    "$out/licenses/Vulkan-Loader-LICENSE.txt"
cp "$dxvk_source/LICENSE" "$out/licenses/DXVK-LICENSE.txt"
cp "$vkd3d_source/LICENSE" \
    "$out/licenses/vkd3d-proton-LICENSE.txt"
cp "$vkd3d_source/COPYING" \
    "$out/licenses/vkd3d-proton-COPYING.txt"

{
    print "J414s Vulkan + vkd3d-proton bring-up bundle"
    print "Architecture: $target"
    print "Proof level: build/link/import/export audited; not run on J414s"
    print "Headless execution ladder: ICD -> Vulkan -> D3D12 device -> signed-DXIL compute"
    print "Source epoch UTC: $bundle_utc"
} > "$out/BUNDLE-MANIFEST.txt"

(cd "$out" && find . -type f ! -name SHA256SUMS.txt -print0 |
    LC_ALL=C sort -z | xargs -0 shasum -a 256 > SHA256SUMS.txt)
python3 "$port/validate-runtime-bundle.py" "$out" --arch "$target"
print "J414s Vulkan + vkd3d-proton $target bundle packaged at $out"
cat "$out/BUNDLE-MANIFEST.txt"
