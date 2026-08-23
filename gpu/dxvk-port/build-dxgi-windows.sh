#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -euo pipefail

port=${0:A:h}
project_dir=${port:h:h}
dxvk_source=${DXVK_SOURCE:?set DXVK_SOURCE}
dxvk_pin=1a5919b7edd111887648d1e8bf0c32733e2e00d3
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
for required in "$meson" "$ninja" "$readobj" "$objdump" "$strip" \
    /opt/homebrew/bin/glslangValidator; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

actual_pin=$(git -C "$dxvk_source" rev-parse HEAD)
[[ $actual_pin == $dxvk_pin ]] || {
    print -u2 "DXVK source is $actual_pin; required pin is $dxvk_pin"
    exit 2
}
submodule_status=$(git -C "$dxvk_source" submodule status --recursive)
if print -r -- "$submodule_status" | rg -q '^[+-U]'; then
    print -u2 "DXVK has an uninitialized or incorrectly pinned submodule"
    exit 2
fi

mkdir -p "$build_root"
scratch=$(mktemp -d /tmp/dxvk-dxgi.XXXXXX)
cleanup() {
    if [[ ${KEEP_SCRATCH:-0} == 1 ]]; then
        print -u2 "preserving DXVK scratch tree: $scratch"
        return
    fi
    case $scratch in
        /tmp/dxvk-dxgi.*) rm -rf -- "$scratch" ;;
        *) print -u2 "refusing to remove unexpected scratch path: $scratch" ;;
    esac
}
trap cleanup EXIT INT TERM

git -C "$dxvk_source" archive "$dxvk_pin" | tar -xf - -C "$scratch"
while read -r submodule_pin submodule_path description; do
    submodule_pin=${submodule_pin#[-+U]}
    [[ $(git -C "$dxvk_source/$submodule_path" rev-parse HEAD) == $submodule_pin ]] || {
        print -u2 "submodule checkout does not match pin: $submodule_path"
        exit 2
    }
    mkdir -p "$scratch/$submodule_path"
    git -C "$dxvk_source/$submodule_path" archive "$submodule_pin" |
        tar -xf - -C "$scratch/$submodule_path"
done < <(print -r -- "$submodule_status")

resolved_cross_file=$scratch/cross-$target.txt
sed "s|[$]TOOLCHAINS|$toolchains|g" "$cross_file" > "$resolved_cross_file"
export PATH=$toolchains/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:$PATH
export SOURCE_DATE_EPOCH=$(git -C "$dxvk_source" show -s --format=%ct "$dxvk_pin")
build_dir=$scratch/build-win-$target
# Release + asserts-off for the same reason as build-d3d11-windows.sh: meson
# defaults to a debug, unoptimized, assert-enabled build, and an assert in a
# UMD abort()s its host process (dwm.exe).
"$meson" setup "$build_dir" "$scratch" --cross-file="$resolved_cross_file" \
    --buildtype=release -Db_ndebug=true
"$ninja" -C "$build_dir" src/dxgi/dxgi.dll

dll=$build_dir/src/dxgi/dxgi.dll
[[ -f $dll ]] || { print -u2 "missing DXVK DXGI artifact: $dll"; exit 3; }
out=$build_root/dxvk-dxgi-windows/$target
mkdir -p "$out/bin" "$out/symbols"
cp "$dll" "$out/symbols/dxgi.unstripped.dll"
cp "$dll" "$out/bin/dxgi.dll"
"$strip" "$out/bin/dxgi.dll"

headers=$($readobj --file-headers --coff-exports "$out/bin/dxgi.dll")
[[ $headers == *"IMAGE_FILE_MACHINE_$pe_machine"* ]] || {
    print -u2 "dxgi.dll has the wrong PE machine"
    exit 3
}
export_count=$(print -r -- "$headers" | rg -c '^[[:space:]]+Name: ' || true)
named_export_count=$(print -r -- "$headers" | \
    rg -c '^[[:space:]]+Name: [^[:space:]]' || true)
null_export_count=$(print -r -- "$headers" | \
    rg -c '^[[:space:]]+RVA: 0x0$' || true)
# DXVK's dxgi.def intentionally reserves ordinals 12 through 15 with null
# RVAs between its five named entry points. Preserve and validate that exact
# ABI shape instead of treating the reserved ordinals as named exports.
[[ $export_count == 9 && $named_export_count == 5 && $null_export_count == 4 ]] || {
    print -u2 "dxgi.dll has an unexpected named/reserved export shape"
    exit 3
}
for symbol in CreateDXGIFactory CreateDXGIFactory1 CreateDXGIFactory2 \
              DXGIDeclareAdapterRemovalSupport DXGIGetDebugInterface1; do
    print -r -- "$headers" | rg -Fq "Name: $symbol" || {
        print -u2 "dxgi.dll is missing export $symbol"
        exit 3
    }
done
imports=$($objdump -p "$out/bin/dxgi.dll")
if print -r -- "$imports" | rg -qi \
    'DLL Name: (libwinpthread|libgcc|libstdc\+\+)'; then
    print -u2 "dxgi.dll has a non-system MinGW runtime dependency"
    exit 3
fi

{
    print "DXVK commit: $dxvk_pin"
    print "Architecture: $target ($triple)"
    print "Patches: none"
    print "Build target: DXGI provider required by vkd3d-proton"
    print
    print "Submodules:"
    print -r -- "$submodule_status"
} > "$out/BUILD-MANIFEST.txt"
(cd "$out" && shasum -a 256 bin/dxgi.dll symbols/dxgi.unstripped.dll \
    > SHA256SUMS.txt)

print "DXVK DXGI Windows $target package built at $out"
cat "$out/SHA256SUMS.txt"
