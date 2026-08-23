#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Package the app-local D3D11 bundle: DXVK's d3d11.dll + dxgi.dll over the
# Honeykrisp Vulkan ICD, with the probes and the headless ladder that exercise
# them.
#
# Cloned from gpu/vkd3d-port/package-runtime.sh, minus the driver-catalog
# verification: this bundle installs nothing.  It is a directory you copy next
# to an executable, which is the whole point -- app-local DLL resolution finds
# these DLLs before System32's, so no registry write and no signed driver is
# involved.  (What that CANNOT do is accelerate DWM; see
# docs/gpu/dwm-and-wddm-assessment.md.)
#
# d3d11.dll and dxgi.dll SHIP TOGETHER, always.  DXVK's d3d11 statically
# imports dxgi and then queries DXVK-private interfaces on the DXGI objects it
# receives, so pairing it with Microsoft's DXGI fails at device creation.
# validate-runtime-bundle.py asserts the pairing from d3d11.dll's real import
# table rather than trusting this script to have copied both.
set -euo pipefail

port=${0:A:h}
project_dir=${port:h:h}
build_root=${BUILD_ROOT:-$project_dir/build}
target=${1:-arm64}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
mesa_source=${MESA_SOURCE:?set MESA_SOURCE}
loader_source=${VULKAN_LOADER_SOURCE:?set VULKAN_LOADER_SOURCE}
dxvk_source=${DXVK_SOURCE:?set DXVK_SOURCE}

case $target in
    arm64) user_pe_machine=ARM64 ;;
    x64) user_pe_machine=AMD64 ;;
    *) print -u2 "usage: $0 [arm64|x64]"; exit 2 ;;
esac

[[ -x $readobj ]] || { print -u2 "missing dependency: $readobj"; exit 2; }

dxvk=$build_root/dxvk-d3d11-windows/$target
# The AGXKMD ICD by default: it is the configuration that has enumerated a
# physical device on hardware.  Set HONEYKRISP_COMPONENT=honeykrisp-d3dkmt-windows
# to bundle the D3DKMT build instead, which needs a working AppleAgxWddm.
honeykrisp_component=${HONEYKRISP_COMPONENT:-honeykrisp-windows}
honeykrisp=$build_root/$honeykrisp_component/$target
loader=$build_root/vulkan-loader-windows/$target
probes=$project_dir/gpu/vkprobe
# A non-default ICD gets its own bundle directory.  Two bundles that differ
# only in which vulkan_asahi.dll they contain, sharing one path, is exactly the
# kind of thing that gets deployed by accident.
case $honeykrisp_component in
    honeykrisp-windows) bundle_name=j414s-d3d11-dxvk ;;
    honeykrisp-d3dkmt-windows) bundle_name=j414s-d3d11-dxvk-d3dkmt ;;
    *) print -u2 "unknown HONEYKRISP_COMPONENT: $honeykrisp_component"; exit 2 ;;
esac
out=$build_root/$bundle_name/$target
bundle_epoch=${SOURCE_DATE_EPOCH:-$(git -C "$project_dir" show -s --format=%ct HEAD)}
bundle_utc=$(date -u -r "$bundle_epoch" +%Y-%m-%dT%H:%M:%SZ)
icd_sha256=$(shasum -a 256 "$honeykrisp/bin/vulkan_asahi.dll" | awk '{print $1}')
# Packaging a new binary must not inherit an older hardware claim. Automation
# may set this only after the complete bounded ladder passes for these exact
# component hashes.
runtime_proof=${J414S_D3D11_PROOF_LEVEL:-build/link/import/export and bounded-runner audited; D3D11 hardware gate pending}

required=(
    "$dxvk/bin/d3d11.dll"
    "$dxvk/bin/dxgi.dll"
    "$dxvk/symbols/d3d11.unstripped.dll"
    "$dxvk/symbols/dxgi.unstripped.dll"
    "$dxvk/BUILD-MANIFEST.txt"
    "$dxvk/SHA256SUMS.txt"
    "$honeykrisp/bin/vulkan_asahi.dll"
    "$honeykrisp/icd/asahi_icd.json"
    "$honeykrisp/symbols/vulkan_asahi.unstripped.dll"
    "$honeykrisp/BUILD-MANIFEST.txt"
    "$honeykrisp/SHA256SUMS.txt"
    "$loader/bin/vulkan-1.dll"
    "$loader/symbols/vulkan-1.unstripped.dll"
    "$loader/BUILD-MANIFEST.txt"
    "$loader/SHA256SUMS.txt"
    "$probes/d3d11probe-$target.exe"
    "$probes/icdprobe-$target.exe"
    "$probes/vkprobe-$target.exe"
    "$port/run-headless-d3d11.cmd"
    "$port/run-d3d11-smoke.ps1"
    "$port/dwm-evidence.cmd"
    "$port/RUNTIME-BUNDLE.md"
    "$port/validate-runtime-bundle.py"
    "$project_dir/docs/gpu/dwm-and-wddm-assessment.md"
)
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
    local headers=$($readobj --file-headers "$file")
    [[ $headers == *"IMAGE_FILE_MACHINE_$user_pe_machine"* ]] || {
        print -u2 "${file:t} has the wrong PE machine; expected $user_pe_machine"
        exit 3
    }
}

verify_component "$dxvk"
verify_component "$honeykrisp"
verify_component "$loader"

for file in \
    "$dxvk/bin/d3d11.dll" "$dxvk/bin/dxgi.dll" \
    "$honeykrisp/bin/vulkan_asahi.dll" "$loader/bin/vulkan-1.dll" \
    "$probes/d3d11probe-$target.exe" "$probes/icdprobe-$target.exe" \
    "$probes/vkprobe-$target.exe"; do
    verify_pe_machine "$file"
done

case $out in
    "$build_root"/j414s-d3d11-dxvk/arm64|"$build_root"/j414s-d3d11-dxvk/x64|\
    "$build_root"/j414s-d3d11-dxvk-d3dkmt/arm64|\
    "$build_root"/j414s-d3d11-dxvk-d3dkmt/x64)
        rm -rf -- "$out"
        ;;
    *)
        print -u2 "refusing to replace unexpected bundle path: $out"
        exit 3
        ;;
esac
mkdir -p "$out/bin" "$out/icd" "$out/symbols" "$out/manifests" "$out/licenses" \
    "$out/docs"

# Everything an application resolves lives in bin/, side by side, because
# app-local resolution is directory-scoped: splitting them would reintroduce
# System32's copies for whichever half was moved.
cp "$dxvk/bin/d3d11.dll" "$dxvk/bin/dxgi.dll" "$out/bin/"
cp "$loader/bin/vulkan-1.dll" "$out/bin/"
cp "$honeykrisp/bin/vulkan_asahi.dll" "$out/bin/"
cp "$probes/d3d11probe-$target.exe" "$probes/icdprobe-$target.exe" \
    "$probes/vkprobe-$target.exe" "$out/bin/"
cp "$honeykrisp/icd/asahi_icd.json" "$out/icd/"
cp "$dxvk/symbols/d3d11.unstripped.dll" "$dxvk/symbols/dxgi.unstripped.dll" \
    "$loader/symbols/vulkan-1.unstripped.dll" \
    "$honeykrisp/symbols/vulkan_asahi.unstripped.dll" "$out/symbols/"
cp "$port/run-headless-d3d11.cmd" "$port/run-d3d11-smoke.ps1" \
    "$port/dwm-evidence.cmd" "$out/"
cp "$port/RUNTIME-BUNDLE.md" "$out/README.md"
cp "$project_dir/docs/gpu/dwm-and-wddm-assessment.md" "$out/docs/"
cp "$dxvk/BUILD-MANIFEST.txt" "$out/manifests/dxvk-d3d11.txt"
cp "$honeykrisp/BUILD-MANIFEST.txt" "$out/manifests/honeykrisp.txt"
cp "$loader/BUILD-MANIFEST.txt" "$out/manifests/vulkan-loader.txt"

cp "$project_dir/LICENSES.md" "$out/licenses/project-LICENSES.md"
cp "$mesa_source/docs/license.rst" "$out/licenses/Mesa-license.rst"
cp "$loader_source/LICENSE.txt" "$out/licenses/Vulkan-Loader-LICENSE.txt"
cp "$dxvk_source/LICENSE" "$out/licenses/DXVK-LICENSE.txt"

{
    print "J414s app-local D3D11 (DXVK) bundle"
    print "Architecture: $target"
    print "Vulkan ICD: $honeykrisp_component"
    if [[ $honeykrisp_component == honeykrisp-d3dkmt-windows ]]; then
        print "REQUIRES a working AppleAgxWddm miniport; enumerates nothing without one"
    fi
    print "Proof level: $runtime_proof"
    print "Execution ladder: direct ICD -> Vulkan loader -> DXVK D3D11 -> compute -> raster -> readback"
    print "Honeykrisp production ICD SHA256: $icd_sha256"
    print "Installs nothing: copy bin/ next to an executable, or run the ladder here"
    print "Does NOT accelerate DWM -- see docs/dwm-and-wddm-assessment.md"
    print "Source epoch UTC: $bundle_utc"
} > "$out/BUNDLE-MANIFEST.txt"

(cd "$out" && find . -type f ! -name SHA256SUMS.txt -print0 |
    LC_ALL=C sort -z | xargs -0 shasum -a 256 > SHA256SUMS.txt)
python3 "$port/validate-runtime-bundle.py" "$out" --arch "$target"
print "J414s app-local D3D11 $target bundle packaged at $out"
cat "$out/BUNDLE-MANIFEST.txt"
