#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-cpufreq}
driver=$project_dir/drivers/AppleCpuFreq
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33

for required in "$compiler" "$linker" "$readobj" \
    "$wdk_include/km/wdm.h" "$sdk_include/shared/ntdef.h" \
    "$wdf_include/wdf.h" "$wdf_lib/wdfdriverentry.lib" \
    "$wdf_lib/wdfldr.lib" "$wdk_lib/ntoskrnl.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim"
    /I "$wdf_include"
    /I "$wdk_include/km/crt"
    /I "$wdk_include/km"
    /I "$wdk_include/shared"
    /I "$sdk_include/shared"
    /I "$sdk_include/ucrt"
    /I "$driver"
)
flags=(
    --target=aarch64-pc-windows-msvc
    /nologo /c /W4 /WX /kernel /GS- /guard:cf /Zl
    /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes
    /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic
    /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference
    /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations
    /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable
    /clang:-Wno-switch
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DDBG=1
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$driver/AppleCpuFreq.c"
    "$driver/AppleCpuFreqCore.c"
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
    /debug:full /timestamp:0 "/out:$out/AppleCpuFreq.sys" \
    "/pdb:$out/AppleCpuFreq.pdb" $objects \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

sed 's/\$ARCH\$/arm64/g' "$driver/AppleCpuFreq.inx" > "$out/AppleCpuFreq.inf"
if rg -q '\$[A-Za-z][A-Za-z0-9_]*\$' "$out/AppleCpuFreq.inf"; then
    print -u2 "AppleCpuFreq.inf contains unresolved stamp variables"
    exit 3
fi
headers=$("$readobj" --file-headers --coff-imports "$out/AppleCpuFreq.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* && \
   $headers == *"Name: WDFLDR.SYS"* ]] || {
    print -u2 'AppleCpuFreq architecture or KMDF import is invalid'; exit 3
}
[[ $headers != *IMAGE_DLL_CHARACTERISTICS_TERMINAL_SERVER_AWARE* ]] || {
    print -u2 'AppleCpuFreq.sys is terminal-server aware'; exit 3
}

python3 "$script_dir/verify-windows-arm64-pe.py" --kind native \
    --receipt "$out/driver-pe-validation.json" "$out/AppleCpuFreq.sys"
shasum -a 256 "$out/AppleCpuFreq.sys" "$out/AppleCpuFreq.pdb" \
    "$out/AppleCpuFreq.inf" > "$out/SHA256SUMS.txt"
print "AppleCpuFreq ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"

# Build the explicit query/set diagnostic client from the same ABI header.
imports=$out/sdk-arm64-imports
sdk_arm64_package=${SDK_ARM64_PACKAGE:-$asahi_root/build/deps/microsoft.windows.sdk.cpp.arm64.10.0.26100.6584.nupkg}
python3 - "$sdk_arm64_package" "$imports" <<'PYIMPORTS'
import pathlib, sys, zipfile
out = pathlib.Path(sys.argv[2]); out.mkdir(parents=True, exist_ok=True)
with zipfile.ZipFile(sys.argv[1]) as package:
    for name in ("kernel32.Lib", "SetupAPI.Lib", "shell32.lib"):
        (out / name).write_bytes(package.read("c/um/arm64/" + name))
PYIMPORTS
"$compiler" --target=aarch64-pc-windows-msvc /nologo /c /W4 /WX /GS- /Zl /Oi- \
    /clang:-Wno-pragma-pack /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path \
    /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-microsoft-anon-tag \
    /I "$wdk_include/km/crt" /I "$sdk_include/um" /I "$sdk_include/shared" /I "$sdk_include/ucrt" \
    "/Fo$out/cpufreq-control.obj" -- "$project_dir/tools/cpufreq-control.c"
"$linker" /machine:arm64 /subsystem:console,6.2 /osversion:10.0 /entry:mainCRTStartup /nodefaultlib \
    /timestamp:0 "/out:$out/cpufreq-control.exe" "$out/cpufreq-control.obj" \
    "$imports/kernel32.Lib" "$imports/SetupAPI.Lib" "$imports/shell32.lib"
"$readobj" --file-headers --coff-imports "$out/cpufreq-control.exe" > "$out/client-pe.txt"
python3 "$script_dir/verify-windows-arm64-pe.py" --kind console \
    --receipt "$out/client-pe-validation.json" "$out/cpufreq-control.exe"
shasum -a 256 "$out/cpufreq-control.exe" >> "$out/SHA256SUMS.txt"
print "Windows query/set client built at $out/cpufreq-control.exe"
