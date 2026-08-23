#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Cross-compile the J414s SD host controller start filter (AppleSdhc.sys) on
# macOS.  Modeled on drivers/AppleSmcGpio/build-macos.sh; the differences are
# all consequences of this being a WDM driver rather than a KMDF one:
#
#   - entry point is DriverEntry, not FxDriverEntry;
#   - nothing from $wdf_lib is linked, and the image imports no WDFLDR.SYS;
#   - correspondingly the INX carries no [.Wdf] section.
#
# See the header comment in AppleSdhc.c for why KMDF cannot express this
# filter.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-sdhc-filter}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" \
    "$wdk_include/km/wdm.h" "$wdk_include/km/ntddk.h" \
    "$sdk_include/shared/ntdef.h" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim"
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
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$driver/AppleSdhcCore.c"
    "$driver/AppleSdhc.c"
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
    /section:.data,RWP /section:.pdata,RP /entry:DriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleSdhc.sys" \
    "/pdb:$out/AppleSdhc.pdb" $objects \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

sed 's/\$ARCH\$/arm64/g' "$driver/AppleSdhc.inx" > "$out/AppleSdhc.inf"

headers=$("$readobj" --file-headers --coff-imports "$out/AppleSdhc.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 'AppleSdhc.sys is not ARM64'
    exit 3
}
[[ $headers == *"Name: ntoskrnl.exe"* ]] || {
    print -u2 'AppleSdhc.sys does not import ntoskrnl.exe'
    exit 3
}
# A WDM filter must NOT drag in the KMDF loader: if WDFLDR ever appears here
# the driver has silently become a KMDF client whose INX registers no
# KmdfService, which is the exact failure tests/test_kmdf_inf_binding.py
# exists to prevent.
[[ $headers != *"Name: WDFLDR.SYS"* ]] || {
    print -u2 'AppleSdhc.sys unexpectedly imports WDFLDR.SYS'
    exit 3
}
# The three imports the filter cannot work without: attach above sdbus,
# forward the START IRP, and hold the stack together while it is in flight.
python3 - "$out/AppleSdhc.sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
for symbol in (b"IoAttachDeviceToDeviceStack", b"IoGetDeviceProperty",
               b"IoAcquireRemoveLockEx", b"IoOpenDeviceRegistryKey"):
    if data.find(symbol) < 0:
        raise SystemExit("missing import %s" % symbol.decode())
PY

shasum -a 256 "$out/AppleSdhc.sys" "$out/AppleSdhc.pdb" "$out/AppleSdhc.inf" \
    > "$out/SHA256SUMS.txt"
print "AppleSdhc ARM64 filter built at $out"
cat "$out/SHA256SUMS.txt"
