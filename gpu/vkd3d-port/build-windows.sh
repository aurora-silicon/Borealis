#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -euo pipefail

port=${0:A:h}
project_dir=${port:h:h}
vkd3d_source=${VKD3D_SOURCE:?set VKD3D_SOURCE}
vkd3d_pin=3dfc6f07d0953b1e8b41705275c2c59cc7374fc5
toolchains=${TOOLCHAINS:?set TOOLCHAINS}
build_root=${BUILD_ROOT:-$project_dir/build}
target=${1:-arm64}

case $target in
    arm64)
        triple=aarch64-w64-mingw32
        cross_file=$port/cross-aarch64-windows.txt
        pe_machine=ARM64
        ;;
    x64)
        triple=x86_64-w64-mingw32
        cross_file=$port/cross-x86_64-windows.txt
        pe_machine=AMD64
        ;;
    *)
        print -u2 "usage: $0 [arm64|x64]"
        exit 2
        ;;
esac

meson=$toolchains/mesa-venv/bin/meson
ninja=${NINJA:-/opt/homebrew/bin/ninja}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
objdump=${LLVM_OBJDUMP:-/opt/homebrew/opt/llvm/bin/llvm-objdump}
strip=${LLVM_STRIP:-$toolchains/llvm-mingw/bin/llvm-strip}
widl=$toolchains/llvm-mingw/bin/$triple-widl

for required in "$meson" "$ninja" "$readobj" "$objdump" "$strip" \
    "$widl" /opt/homebrew/bin/glslangValidator; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

actual_pin=$(git -C "$vkd3d_source" rev-parse HEAD)
[[ $actual_pin == $vkd3d_pin ]] || {
    print -u2 "vkd3d-proton source is $actual_pin; required pin is $vkd3d_pin"
    exit 2
}
submodule_status=$(git -C "$vkd3d_source" submodule status --recursive)
if print -r -- "$submodule_status" | rg -q '^[+-U]'; then
    print -u2 "vkd3d-proton has an uninitialized or incorrectly pinned submodule"
    print -u2 -- "$submodule_status"
    exit 2
fi

mkdir -p "$build_root"
scratch=$(mktemp -d /tmp/vkd3d-proton.XXXXXX)
cleanup() {
    if [[ ${KEEP_SCRATCH:-0} == 1 ]]; then
        print -u2 "preserving vkd3d-proton scratch tree: $scratch"
        return
    fi
    case $scratch in
        /tmp/vkd3d-proton.*) rm -rf -- "$scratch" ;;
        *) print -u2 "refusing to remove unexpected scratch path: $scratch" ;;
    esac
}
trap cleanup EXIT INT TERM

# Reconstruct a clean, network-independent source tree. Git's top-level
# archive intentionally excludes submodule contents, so archive each pinned
# nested checkout into its recorded path as well.
git -C "$vkd3d_source" archive "$vkd3d_pin" | tar -xf - -C "$scratch"
while read -r submodule_pin submodule_path description; do
    submodule_pin=${submodule_pin#[-+U]}
    [[ $(git -C "$vkd3d_source/$submodule_path" rev-parse HEAD) == $submodule_pin ]] || {
        print -u2 "submodule checkout does not match pin: $submodule_path"
        exit 2
    }
    mkdir -p "$scratch/$submodule_path"
    git -C "$vkd3d_source/$submodule_path" archive "$submodule_pin" |
        tar -xf - -C "$scratch/$submodule_path"
done < <(print -r -- "$submodule_status")

resolved_cross_file=$scratch/cross-$target.txt
sed "s|[$]TOOLCHAINS|$toolchains|g" "$cross_file" > "$resolved_cross_file"

export PATH=$toolchains/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:$PATH
export SOURCE_DATE_EPOCH=$(git -C "$vkd3d_source" show -s --format=%ct "$vkd3d_pin")
build_dir=$scratch/build-win-$target
"$meson" setup "$build_dir" "$scratch" --cross-file="$resolved_cross_file"
"$ninja" -C "$build_dir"

d3d12=$build_dir/libs/d3d12/d3d12.dll
d3d12core=$build_dir/libs/d3d12core/d3d12core.dll
for dll in "$d3d12" "$d3d12core"; do
    [[ -f $dll ]] || { print -u2 "missing vkd3d-proton artifact: $dll"; exit 3; }
done

out=$build_root/vkd3d-proton-windows/$target
mkdir -p "$out/bin" "$out/symbols"
cp "$d3d12" "$out/symbols/d3d12.unstripped.dll"
cp "$d3d12core" "$out/symbols/d3d12core.unstripped.dll"
cp "$d3d12" "$out/bin/d3d12.dll"
cp "$d3d12core" "$out/bin/d3d12core.dll"
"$strip" "$out/bin/d3d12.dll" "$out/bin/d3d12core.dll"

validate_dll() {
    local dll=$1
    local expected_count=$2
    shift 2
    local headers=$($readobj --file-headers --coff-exports "$dll")
    [[ $headers == *"IMAGE_FILE_MACHINE_$pe_machine"* ]] || {
        print -u2 "${dll:t} has the wrong PE machine"
        exit 3
    }
    local actual_count=$(print -r -- "$headers" | rg -c '^[[:space:]]+Name: ' || true)
    [[ $actual_count == $expected_count ]] || {
        print -u2 "${dll:t} exports $actual_count symbols; expected $expected_count"
        exit 3
    }
    local symbol
    for symbol in "$@"; do
        print -r -- "$headers" | rg -Fq "Name: $symbol" || {
            print -u2 "${dll:t} is missing export $symbol"
            exit 3
        }
    done
    local imports=$($objdump -p "$dll")
    local allowed_imports
    case ${dll:t} in
        d3d12.dll)
            allowed_imports='^(api-ms-win-[a-z0-9.-]+\.dll|KERNEL32\.dll)$'
            ;;
        d3d12core.dll)
            allowed_imports='^(api-ms-win-[a-z0-9.-]+\.dll|ADVAPI32\.dll|GDI32\.dll|KERNEL32\.dll|dxgi\.dll)$'
            ;;
        *)
            print -u2 "no reviewed import allowlist for ${dll:t}"
            exit 3
            ;;
    esac
    local unexpected_imports=$(print -r -- "$imports" |
        sed -n 's/^[[:space:]]*DLL Name: //p' |
        rg -vi "$allowed_imports" || true)
    if [[ -n $unexpected_imports ]]; then
        print -u2 "${dll:t} has imports outside the reviewed allowlist:"
        print -u2 -- "$unexpected_imports"
        exit 3
    fi
}

validate_dll "$out/bin/d3d12.dll" 8 \
    D3D12CreateDevice D3D12GetDebugInterface \
    D3D12CreateRootSignatureDeserializer \
    D3D12CreateVersionedRootSignatureDeserializer \
    D3D12EnableExperimentalFeatures D3D12GetInterface \
    D3D12SerializeRootSignature D3D12SerializeVersionedRootSignature
validate_dll "$out/bin/d3d12core.dll" 2 D3D12GetInterface D3D12SDKVersion

core_imports=$($objdump -p "$out/bin/d3d12core.dll")
print -r -- "$core_imports" | rg -qi 'DLL Name: dxgi\.dll' || {
    print -u2 "d3d12core.dll does not import its required DXGI provider"
    exit 3
}

{
    print "vkd3d-proton commit: $vkd3d_pin"
    print "Architecture: $target ($triple)"
    print "Patches: none"
    print "Runtime dependency: a same-architecture dxgi.dll"
    print "Build kind: production vkd3d-proton D3D12-on-Vulkan layer"
    print
    print "Submodules:"
    print -r -- "$submodule_status"
} > "$out/BUILD-MANIFEST.txt"
(cd "$out" && shasum -a 256 \
    bin/d3d12.dll bin/d3d12core.dll \
    symbols/d3d12.unstripped.dll symbols/d3d12core.unstripped.dll \
    > SHA256SUMS.txt)

print "vkd3d-proton Windows $target package built at $out"
cat "$out/SHA256SUMS.txt"
