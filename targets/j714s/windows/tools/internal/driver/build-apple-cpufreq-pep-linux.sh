#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=${AURORA_REPO_ROOT:-$(CDPATH= cd -- "$root/../../.." && pwd)}
driver=$project_dir/drivers/AppleCpuFreq
dep=${WINDOWS_DEPS_ROOT:-$project_dir/build/deps}
wdk=${WDK_ROOT:-$dep/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$dep/windows-sdk-cpp-26100.6584/package/c}
out=${OUT_DIR:-$project_dir/build/cpufreq-pep-m5}
mkdir -p "$out/include"
cp "$wdk/Include/10.0.26100.0/km/wdm.h" "$out/include/wdm.h"
sed -i 's/&##_variable/\&_variable/' "$out/include/wdm.h"
inc=(/I "$out/include" /I "$driver" /I "$wdk/Include/10.0.26100.0/km/crt" /I "$wdk/Include/10.0.26100.0/km" /I "$wdk/Include/10.0.26100.0/shared" /I "$sdk/Include/10.0.26100.0/shared" /I "$sdk/Include/10.0.26100.0/ucrt")
flags=(--target=aarch64-pc-windows-msvc /nologo /c /O2 /Z7 /W4 /WX /kernel /GS- /guard:cf /Zl /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00 /clang:-mgeneral-regs-only /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag /clang:-Wno-unused-but-set-variable /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline /clang:-Wno-microsoft-include)
if [[ ${FEEDBACK_CACHE_DIAGNOSTIC:-0} == 1 ]];then
 flags+=(/DAPPLE_CPUFREQ_FEEDBACK_CACHE_DIAGNOSTIC=1)
fi
for file in AppleCpuFreqPep AppleCpuFreqM5Backend;do
 clang-cl "${flags[@]}" "${inc[@]}" "$driver/$file.c" "/Fo$out/$file.obj"
done
clang --target=aarch64-pc-windows-msvc -c "$driver/AppleCpuFreqHvc.S" -o "$out/AppleCpuFreqHvc.obj"
lib=$wdk/Lib/10.0.26100.0/km/ARM64
lld-link /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text /merge:memset_=.text /section:.text,ERP /section:.rdata,RP /section:.data,RWP /section:.pdata,RP /entry:DriverEntry /debug:full /timestamp:0 "/out:$out/AppleCpuFreqPep.sys" "/pdb:$out/AppleCpuFreqPep.pdb" "/map:$out/AppleCpuFreqPep.map" "$out/AppleCpuFreqPep.obj" "$out/AppleCpuFreqM5Backend.obj" "$out/AppleCpuFreqHvc.obj" "$lib/ntoskrnl.lib" "$lib/hal.lib" "$lib/wdmsec.lib" "$lib/libcntpr.lib" "$lib/bufferoverflowfastfailk.lib"
llvm-readobj --file-headers --coff-imports "$out/AppleCpuFreqPep.sys" > "$out/image-info.txt"
sha256sum "$out/AppleCpuFreqPep.sys" > "$out/SHA256SUMS.txt"
cat "$out/SHA256SUMS.txt"
