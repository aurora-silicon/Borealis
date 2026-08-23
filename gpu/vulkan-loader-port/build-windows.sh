#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

port=${0:A:h}
project_dir=${port:h:h}
loader_source=${VULKAN_LOADER_SOURCE:?set VULKAN_LOADER_SOURCE}
headers_source=${VULKAN_HEADERS_SOURCE:?set VULKAN_HEADERS_SOURCE}
loader_pin=59a70594de4559fd3aed73fe8ac2d6c48ca002d4
headers_pin=d314eae73fdc90847bb8304a86ee7c6a8ee023b6
toolchains=${TOOLCHAINS:?set TOOLCHAINS}
build_root=${BUILD_ROOT:-$project_dir/build}
target=${1:-arm64}

case $target in
    arm64)
        triple=aarch64-w64-mingw32
        processor=aarch64
        pe_machine=ARM64
        ;;
    x64)
        triple=x86_64-w64-mingw32
        processor=x86_64
        pe_machine=AMD64
        ;;
    *)
        print -u2 "usage: $0 [arm64|x64]"
        exit 2
        ;;
esac

cmake=${CMAKE:-/opt/homebrew/bin/cmake}
ninja=${NINJA:-/opt/homebrew/bin/ninja}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
objdump=${LLVM_OBJDUMP:-/opt/homebrew/opt/llvm/bin/llvm-objdump}
strip=${LLVM_STRIP:-$toolchains/llvm-mingw/bin/llvm-strip}
for required in "$cmake" "$ninja" "$readobj" "$objdump" "$strip"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done
[[ $(git -C "$loader_source" rev-parse HEAD) == $loader_pin ]] || {
    print -u2 "Vulkan-Loader source is not at the required pin"
    exit 2
}
[[ $(git -C "$headers_source" rev-parse HEAD) == $headers_pin ]] || {
    print -u2 "Vulkan-Headers source is not at the required pin"
    exit 2
}

mkdir -p "$build_root"
scratch=$(mktemp -d /tmp/vulkan-loader.XXXXXX)
cleanup() {
    if [[ ${KEEP_SCRATCH:-0} == 1 ]]; then
        print -u2 "preserving Vulkan-Loader scratch tree: $scratch"
        return
    fi
    case $scratch in
        /tmp/vulkan-loader.*) rm -rf -- "$scratch" ;;
        *) print -u2 "refusing to remove unexpected scratch path: $scratch" ;;
    esac
}
trap cleanup EXIT INT TERM

mkdir -p "$scratch/loader" "$scratch/headers"
git -C "$loader_source" archive "$loader_pin" | tar -xf - -C "$scratch/loader"
git -C "$headers_source" archive "$headers_pin" | tar -xf - -C "$scratch/headers"

toolchain=$scratch/toolchain-$target.cmake
sed -e "s|@PROCESSOR@|$processor|g" \
    -e "s|@TRIPLE@|$triple|g" \
    -e "s|@TOOLCHAINS@|$toolchains|g" \
    "$port/toolchain-windows.cmake.in" > "$toolchain"
headers_install=$scratch/headers-install
"$cmake" -S "$scratch/headers" -B "$scratch/headers-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$headers_install"
"$cmake" --install "$scratch/headers-build"

loader_install=$scratch/loader-install
export SOURCE_DATE_EPOCH=$(git -C "$loader_source" show -s --format=%ct "$loader_pin")
"$cmake" -S "$scratch/loader" -B "$scratch/loader-build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$toolchain" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$loader_install" \
    -DVULKAN_HEADERS_INSTALL_DIR="$headers_install" -DBUILD_TESTS=OFF \
    -DUSE_GAS=ON
"$cmake" --build "$scratch/loader-build"
"$cmake" --install "$scratch/loader-build"

dll=$loader_install/bin/vulkan-1.dll
[[ -f $dll ]] || { print -u2 "missing Vulkan loader artifact: $dll"; exit 3; }
out=$build_root/vulkan-loader-windows/$target
mkdir -p "$out/bin" "$out/symbols"
cp "$dll" "$out/symbols/vulkan-1.unstripped.dll"
cp "$dll" "$out/bin/vulkan-1.dll"
"$strip" "$out/bin/vulkan-1.dll"

headers=$($readobj --file-headers --coff-exports "$out/bin/vulkan-1.dll")
[[ $headers == *"IMAGE_FILE_MACHINE_$pe_machine"* ]] || {
    print -u2 "vulkan-1.dll has the wrong PE machine"
    exit 3
}
for symbol in vkCreateInstance vkEnumerateInstanceExtensionProperties \
              vkGetDeviceProcAddr vkGetInstanceProcAddr; do
    print -r -- "$headers" | rg -Fq "Name: $symbol" || {
        print -u2 "vulkan-1.dll is missing export $symbol"
        exit 3
    }
done
imports=$($objdump -p "$out/bin/vulkan-1.dll")
if print -r -- "$imports" | rg -qi \
    'DLL Name: (libwinpthread|libgcc|libstdc\+\+)'; then
    print -u2 "vulkan-1.dll has a non-system MinGW runtime dependency"
    exit 3
fi

{
    print "Vulkan-Loader commit: $loader_pin"
    print "Vulkan-Headers commit: $headers_pin"
    print "Architecture: $target ($triple)"
    print "Patches: none"
} > "$out/BUILD-MANIFEST.txt"
(cd "$out" && shasum -a 256 bin/vulkan-1.dll \
    symbols/vulkan-1.unstripped.dll > SHA256SUMS.txt)

print "Vulkan-Loader Windows $target package built at $out"
cat "$out/SHA256SUMS.txt"
