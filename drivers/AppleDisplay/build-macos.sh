#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build AppleDisplay.sys (WDDM display-only miniport) from macOS with
# clang-cl/lld-link against the pinned WDK, mirroring
# drivers/AppleMtpHid/build-macos.sh.  NOT KMDF: entry is DriverEntry and the
# KMDOD initialization shim is statically supplied by displib.lib.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${ASI_ASAHI_WORKSPACE:-${NTASI_ASAHI_WORKSPACE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon}}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-display}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" \
    "$wdk_include/km/dispmprt.h" "$sdk_include/shared/d3dkmdt.h" \
    "$wdk_lib/displib.lib"; do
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
    --target=aarch64-pc-windows-msvc /nologo /c /W4 /WX /kernel /GS
    /guard:cf /Zl /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    # HVCI / NX pool. Note what this define does and does not do: it only
    # affects the LEGACY ExAllocatePoolWithTag family, and even there it is
    # inert unless DriverEntry calls ExInitializeDriverRuntime(DrvRtPoolNxOptIn).
    # This driver allocates exclusively through ExAllocatePool2 with explicit
    # POOL_FLAG_NON_PAGED, which is non-executable by definition, so the define
    # changes nothing today. It is kept as defence in depth, and the guard
    # below -- not this flag -- is what actually holds the property.
    /DPOOL_NX_OPTIN=1
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
# Load-regression bisect switches (see the dcpep runtime header).  Example:
# AGXW_EXTRA_DEFINES="/DAGXW_ENABLE_IOMFB_CLIENT=0".  Empty by default.
if [[ -n ${AGXW_EXTRA_DEFINES:-} ]]; then
    flags+=(${=AGXW_EXTRA_DEFINES})
fi
sources=(
    "$driver/../AppleDart/AppleDartCore.c"
    "$driver/../AppleDart/AppleDartX1n1Core.c"
    "$driver/../AppleDart/AppleDartX1n1Platform.c"
    "$driver/../AppleDart/AppleDartHandoffCore.c"
    "$driver/../AppleDart/AppleDartInheritedLookupCore.c"
    "$driver/../AppleDart/AppleDartT8110HandoffMmioCore.c"
    "$driver/../AppleDcp/AppleDcpRtkitTransportCore.c"
    "$driver/../AppleDcp/AppleDcpAfkTransportCore.c"
    "$driver/../AppleDcp/AppleDcpIbootCore.c"
    "$driver/../AppleDcp/AppleDcpIbootPolicyCore.c"
    "$driver/../AppleDcp/AppleDcpIbootRuntimeCore.c"
    "$driver/../AppleDcp/AppleDcpServiceCore.c"
    "$driver/../AppleDcp/AppleDcpDcpepCore.c"
    "$driver/../AppleDcp/AppleDcpDcpepRuntimeCore.c"
    "$driver/../AppleDcp/AppleDcpIomfbCore.c"
    "$driver/../AppleDcp/AppleDcpIomfbV27Core.c"
    "$driver/../AppleRtkit/AppleAfkCore.c"
    "$driver/../AppleRtkit/AppleAfkRuntimeCore.c"
    "$driver/../AppleRtkit/AppleAscCore.c"
    "$driver/../AppleRtkit/AppleRtkitCore.c"
    "$driver/../AppleRtkit/AppleRtkitRuntimeCore.c"
    "$driver/AppleDisplayDartPlatform.c"
    "$driver/AppleDisplayDcpPlatform.c"
    "$driver/AppleDisplayDcpResourceCore.c"
    "$driver/AppleDisplayRtkitPlatform.c"
    "$driver/AppleDisplayBrightnessCore.c"
    "$driver/AppleDisplayCursorCore.c"
    "$driver/AppleDisplayIomfbModeCore.c"
    "$driver/AppleDisplayModeCore.c"
    "$driver/AppleDisplayEdidCore.c"
    "$driver/AppleDisplayPresentCore.c"
    "$driver/AppleDisplayScanoutMapCore.c"
    "$driver/AppleDisplayScanoutStateCore.c"
    "$driver/AppleDisplaySwapCore.c"
    "$driver/AppleDisplayTransactionCore.c"
    "$driver/AppleDisplayIsrCore.c"
    "$driver/AppleDisplay.c"
)
# ARM64 kernel-safety guard. One implementation, shared with the test suite
# (tests/check-kernel-safety.py), so the build and CI cannot disagree about
# what is banned. It strips comments and string literals first, so the prose in
# these files may name the forbidden APIs freely, and it self-tests as part of
# tests/test_kernel_safety.py -- a guard nobody has seen fail is not a guard.
python3 "$project_dir/tests/check-kernel-safety.py" || exit 3

objects=()
for source in $sources; do
    object=$out/${source:t:r}.obj
    "$compiler" $flags $includes "/Fo$object" -- "$source"
    objects+=("$object")
done

security_instrumented=0
for object in $objects; do
    symbols=$("$readobj" --symbols "$object")
    if [[ $symbols == *"Name: __security_check_cookie"* ]]; then
        security_instrumented=1
        break
    fi
done
((security_instrumented == 1)) || {
    print -u2 "AppleDisplay objects are not /GS instrumented"
    exit 3
}

"$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
    /section:.data,RWP /section:.pdata,RP /entry:DriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleDisplay.sys" \
    "/pdb:$out/AppleDisplay.pdb" $objects \
    "$wdk_lib/displib.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

sed 's/\$ARCH\$/arm64/g' "$driver/AppleDisplay.inx" > "$out/AppleDisplay.inf"
headers=$("$readobj" --file-headers --coff-imports "$out/AppleDisplay.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* &&
   $headers == *"Name: ntoskrnl.exe"* ]] || {
    print -u2 "AppleDisplay architecture or import table is invalid"
    exit 3
}
load_config=$("$readobj" --coff-load-config "$out/AppleDisplay.sys")
[[ $load_config == *"SecurityCookie: 0x"* &&
   $load_config != *"SecurityCookie: 0x0"* &&
   $load_config == *"CF_INSTRUMENTED"* ]] || {
    print -u2 "AppleDisplay is missing /GS or Control Flow Guard metadata"
    exit 3
}
# A KMDOD does not IMPORT dxgkrnl: displib.lib is a self-contained shim that
# dynamically loads dxgkrnl at runtime (DlpLoadDxgkrnl -> \Device\DxgKrnl,
# the DXGKrnl service key).  Verify that shim, and our own display code, are
# actually in the image -- the analogue of AppleSmcGpio's GpioClx class-bind
# check.  \Device\DxgKrnl proves DxgkInitializeDisplayOnlyDriver linked;
# DISPLAY\ proves AppleDisplayEdidCore's monitor-HWID path linked.
python3 - "$out/AppleDisplay.sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
if data.find("\\Device\\DxgKrnl".encode("utf-16-le")) < 0:
    raise SystemExit("missing dxgkrnl loader string; displib KMDOD shim not linked")
if data.find(b"DISPLAY\\") < 0:
    raise SystemExit("missing DISPLAY\\ monitor-HWID prefix; EDID core not linked")
PY
shasum -a 256 "$out/AppleDisplay.sys" "$out/AppleDisplay.pdb" \
    "$out/AppleDisplay.inf" > "$out/SHA256SUMS.txt"
print "AppleDisplay ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
