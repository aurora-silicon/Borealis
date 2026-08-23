#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Cross-compile AppleSmcBatteryCore for ARM64 kernel mode and check its
# duplicated battery-class constants against the real Windows headers
# (tests/AppleSmcBatteryAbiCheck.c).  Produces no driver: this is a contract
# check, and it is the only thing that stops the transcribed poclass.h
# constants from silently drifting.
#
# Skips cleanly (exit 0) when the cross toolchain is not installed, so it can
# be wired into a CI step that also runs on machines without the WDK.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
out=${OUT_DIR:-$project_dir/build/apple-smc-battery}

wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0

for required in "$compiler" "$wdk_include/km/wdm.h" "$sdk_include/shared/batclass.h"; do
    if [[ ! -e $required ]]; then
        print "apple-smc-battery: ABI check skipped, missing $required"
        exit 0
    fi
done

# battc.lib is what the eventual miniport links against; its absence means
# the cross-WDK cannot build a battery driver at all, which is worth saying
# out loud now rather than discovering at Step 3.
battc=$wdk/Lib/10.0.26100.0/km/ARM64/battc.lib
[[ -e $battc ]] || print -u2 "apple-smc-battery: warning, battc.lib not found at $battc"

shim=$out/wdk-clang-include
mkdir -p "$out" "$shim"
# Same wdm.h fixup the other drivers' build-macos.sh scripts apply: the
# stock header uses a token-paste form clang rejects.
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags
includes=(
    /I "$shim" /I "$wdk_include/km/crt" /I "$wdk_include/km"
    /I "$wdk_include/shared" /I "$sdk_include/shared" /I "$driver"
)
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /W4 /WX /kernel /GS-
    /guard:cf /Zl
    /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes
    /clang:-Wno-nonportable-include-path /clang:-Wno-ignored-pragma-intrinsic
    /clang:-Wno-pragma-pack /clang:-Wno-microsoft-enum-forward-reference
    /clang:-Wno-visibility /clang:-Wno-deprecated-declarations
    /clang:-Wno-microsoft-anon-tag /clang:-Wno-unused-but-set-variable
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)

"$compiler" $flags $includes "/Fo$out/AppleSmcBatteryCore.obj" -- \
    "$driver/AppleSmcBatteryCore.c"
# The poll plan compiles for kernel mode too: it is linked into the miniport
# and its cadence/granularity constants are what the class callbacks report as
# BatteryGranularityInformation.
"$compiler" $flags $includes "/Fo$out/AppleSmcBatteryPlan.obj" -- \
    "$driver/AppleSmcBatteryPlan.c"
"$compiler" $flags $includes "/Fo$out/AppleSmcBatteryAbiCheck.obj" -- \
    "$driver/tests/AppleSmcBatteryAbiCheck.c"

print "apple-smc-battery: ARM64 kernel build + Windows battery ABI check passed"
