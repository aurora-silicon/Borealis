#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
# Cross-build the standalone D3DKMT Stage-2 memory probe for Windows ARM64.

set -euo pipefail

port=${0:A:h:h}
project=${port:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:-${ASI_ASAHI_WORKSPACE:-$HOME/Developer/Asahi/windows-on-apple-silicon}}
toolchains=${TOOLCHAINS:-$HOME/Toolchains}
build_root=${BUILD_ROOT:-$project/build}

wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
triple=aarch64-w64-mingw32
cc=${CC:-$toolchains/llvm-mingw/bin/$triple-clang}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=$build_root/apple-agx-wddm-tools
headers=$out/winddk

for required in "$cc" "$readobj" \
    "$wdk_include/um/d3d10umddi.h" \
    "$sdk_include/shared/d3dkmthk.h"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

rm -rf -- "$out"
mkdir -p "$headers"

for header in d3d10umddi.h d3dumddi.h \
    d3d10TokenizedProgramFormat.hpp \
    d3d11TokenizedProgramFormat.hpp \
    d3d12TokenizedProgramFormat.hpp; do
    cp "$wdk_include/um/$header" "$headers/"
done
cp "$wdk_include/shared/d3dkmddi.h" "$headers/"
for header in d3dkmthk.h d3dkmdt.h d3dukmdt.h; do
    cp "$sdk_include/shared/$header" "$headers/"
done
for header in dxgiddi.h dxmini.h; do
    cp "$sdk_include/um/$header" "$headers/"
done

"$cc" -std=c11 -O2 -Wall -Wextra -Werror \
    -Wno-unknown-pragmas \
    -Wno-ignored-attributes \
    -Wno-microsoft-enum-forward-reference \
    -D_WIN32_WINNT=0x0A00 \
    -DNTDDI_VERSION=0x0A000010 \
    -I"$headers" \
    -I"$port/core" \
    "$port/tools/agxw-memory-probe.c" \
    -o "$out/agxw-memory-probe.exe" \
    -lgdi32 -ladvapi32 -lkernel32

pe=$("$readobj" --file-headers "$out/agxw-memory-probe.exe")
[[ $pe == *"IMAGE_FILE_MACHINE_ARM64"* ]] || {
    print -u2 "agxw-memory-probe.exe is not ARM64"
    exit 3
}

imports=$("$readobj" --coff-imports "$out/agxw-memory-probe.exe")
[[ $imports == *"Name: GDI32.dll"* || $imports == *"Name: gdi32.dll"* ]] || {
    print -u2 "agxw-memory-probe.exe does not import the D3DKMT thunk provider"
    exit 3
}
if print -r -- "$imports" | grep -qi 'AGXKMD'; then
    print -u2 "agxw-memory-probe.exe unexpectedly references the private render node"
    exit 3
fi

(cd "$out" && shasum -a 256 agxw-memory-probe.exe > SHA256SUMS.txt)
print "AppleAgxWddm memory probe built at $out/agxw-memory-probe.exe"
cat "$out/SHA256SUMS.txt"
