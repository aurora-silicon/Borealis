#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: GPL-2.0-only OR MIT
#
# Cross-build AppleSmcButtons.sys for ARM64 on macOS with clang-cl + lld-link
# against the pinned WDK.  Same shape as ../AppleLidAngle/build-macos.sh: it
# links vhfkm.lib (the button is exposed through VHF) and compiles the sibling
# *Core.c units straight in.  No sibling driver's source is modified.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-smc-buttons}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" \
    "$wdf_lib/wdfdriverentry.lib" "$sdk_include/shared/vhf.h" "$wdk_lib/vhfkm.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim" /I "$wdf_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
)
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /W4 /WX /kernel /GS-
    /guard:cf /Zl /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /clang:-Wno-unused-function
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$driver/AppleSmcButtonsCore.c"
    "$driver/AppleSmcButtonsHidCore.c"
    "$driver/AppleSmcButtonsLink.c"
    "$driver/AppleSmcButtonsHw.c"
    "$driver/AppleSmcButtons.c"
)
objects=()
for source in $sources; do
    object=$out/${source:t:r}.obj
    "$compiler" $flags $includes "/Fo$object" -- "$source"
    objects+=("$object")
done

"$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
    /section:.data,RWP /section:.pdata,RP /entry:FxDriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleSmcButtons.sys" \
    "/pdb:$out/AppleSmcButtons.pdb" $objects \
    "$wdk_lib/vhfkm.lib" \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

sed 's/\$ARCH\$/arm64/g' "$driver/AppleSmcButtons.inx" > "$out/AppleSmcButtons.inf"
headers=$("$readobj" --file-headers --coff-imports "$out/AppleSmcButtons.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* &&
   $headers == *"Name: WDFLDR.SYS"* ]] || {
    print -u2 "AppleSmcButtons architecture or KMDF import is invalid"
    exit 3
}
# vhfkm.lib is a STATIC library, so VHF never appears in the import table.  A
# missing VHF would link and load cleanly and then never publish a HID child.
# Scan for vhfkm's own pool tag to prove the stub really is in the image.
grep -q 'VHFK' "$out/AppleSmcButtons.sys" || {
    print -u2 "AppleSmcButtons contains no vhfkm code; the HID child would never appear"
    exit 3
}
shasum -a 256 "$out/AppleSmcButtons.sys" "$out/AppleSmcButtons.pdb" \
    "$out/AppleSmcButtons.inf" > "$out/SHA256SUMS.txt"
print "AppleSmcButtons ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
