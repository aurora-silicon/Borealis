#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Cross-build AppleAgxWddm.sys (WDDM render miniport, ARM64) from macOS.
#
# Same toolchain shape as drivers/AppleDisplay/build-macos.sh, because both are
# WDM-class display miniports linking displib.lib rather than KMDF drivers:
#   clang-cl --target=aarch64-pc-windows-msvc  +  lld-link /driver
#
# What this proves and what it does not:
#   PROVES  -- the DRIVER_INITIALIZATION_DATA table populates against the
#              pinned WDK's real struct, every DDI prototype matches, and the
#              cap structures have the fields this driver assigns.
#   DOES NOT PROVE -- anything about runtime behaviour. This driver has never
#              been loaded by dxgkrnl.

set -euo pipefail

driver_dir=${0:A:h}
project_dir=${driver_dir:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:-${ASI_ASAHI_WORKSPACE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon}}
out=${OUT_DIR:-${BUILD_ROOT:-$project_dir/build}/apple-agx-wddm}

wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64
sdk_lib=${SDK_LIB_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-arm64-26100.6584/package/c}

CLANG_CL=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
LINKER=${LINKER:-/opt/homebrew/bin/lld-link}
LLVM_READOBJ=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}

for tool in "$CLANG_CL" "$LINKER"; do
    if [[ ! -x $tool ]]; then
        print -u2 "error: $tool not found; install Homebrew LLVM"
        exit 1
    fi
done
if [[ ! -d $wdk_include ]]; then
    print -u2 "error: WDK headers not at $wdk_include (set WDK_ROOT or AURORA_ASAHI_WORKSPACE)"
    exit 1
fi

rm -rf "$out"
mkdir -p "$out/shim"

# clang-cl rejects the MSVC token paste in the WDK's wdm.h. Every kernel driver
# in this repo applies the same one-line shim.
sed 's/&##_variable/\&_variable/g' "$wdk_include/km/wdm.h" > "$out/shim/wdm.h"

cflags=(
    --target=aarch64-pc-windows-msvc
    /c /std:c11 /W4 /WX /kernel /GS /guard:cf /Zl
    /I "$out/shim"
    /I "$wdk_include/km/crt"
    /I "$wdk_include/km"
    /I "$wdk_include/shared"
    /I "$sdk_include/shared"
    /I "$sdk_include/ucrt"
    /I "$driver_dir/core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-uat-core"
    /I "$driver_dir/km"
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    # HVCI. NOTE: this define is INERT on its own -- it only remaps the legacy
    # ExAllocatePoolWithTag family, and only once
    # ExInitializeDriverRuntime(DrvRtPoolNxOptIn) has run, which DriverEntry
    # does. Defining it without that call is protection that reads as present
    # and provides none; task #12 caught exactly that here.
    #
    # It covers allocations inside WDK header inlines we do not control. Our own
    # call sites are held to ExAllocatePool2 and MmMapIoSpaceEx by
    # tests/check-kernel-safety.py, which is the structural guarantee. Neither
    # subsumes the other: a source scan cannot see inside a header inline, and
    # the runtime call cannot stop us writing MmMapIoSpace.
    /DPOOL_NX_OPTIN=1
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
    # Same suppression set drivers/AppleDisplay/build-macos.sh:41-47 uses.
    # Every one of these fires inside WDK headers, not in our code.
    /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /clang:-Wno-unused-command-line-argument
)

sources=(
    "$driver_dir/km/AppleAgxWddm.c"
    "$driver_dir/km/AppleAgxWddmCaps.c"
    "$driver_dir/km/AppleAgxWddmPaging.c"
    "$driver_dir/km/AppleAgxWddmEscape.c"
    "$driver_dir/km/AppleAgxWddmProbe.c"
    "$driver_dir/core/agxw_contract.c"
    "$driver_dir/core/agxw_paging.c"
    "$driver_dir/core/agxw_scanout.c"
    "$driver_dir/core/agxw_startmode.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-uat-core/agx_uat.c"
)

objs=()
for src in $sources; do
    obj="$out/${src:t:r}.obj"
    print "  CC  ${src:t}"
    "$CLANG_CL" $cflags /Fo"$obj" -- "$src"
    objs+=("$obj")
done

print "  LD  AppleAgxWddm.sys"
"$LINKER" /driver /machine:arm64 /subsystem:native,10.0 /guard:cf \
    /nodefaultlib /tsaware:no /entry:DriverEntry \
    /libpath:"$wdk_lib" \
    /out:"$out/AppleAgxWddm.sys" \
    $objs \
    displib.lib ntoskrnl.lib hal.lib libcntpr.lib bufferoverflowfastfailk.lib

# Acceptance gates, in the house style: assert the properties that matter
# rather than trusting the link succeeded.
if ! "$LLVM_READOBJ" --file-headers "$out/AppleAgxWddm.sys" | grep -q 'IMAGE_FILE_MACHINE_ARM64'; then
    print -u2 "error: output is not an ARM64 PE"
    exit 1
fi
# A WDDM miniport does not IMPORT dxgkrnl: displib.lib is a self-contained shim
# that loads it at runtime (DlpLoadDxgkrnl -> \Device\DxgKrnl, the DXGKrnl
# service key). Proving those UTF-16 strings are present is how we know
# DxgkInitialize actually linked rather than being dead-stripped.
# macOS `strings` has no -el, so read the bytes directly, as
# drivers/AppleDisplay/build-macos.sh:134 does.
python3 - "$out/AppleAgxWddm.sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
for needle in ("\\Device\\DxgKrnl", "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\DXGKrnl"):
    if data.find(needle.encode("utf-16-le")) < 0:
        sys.exit(f"error: displib.lib did not link (missing {needle})")
PY

# INF: resolve the architecture stamp and prove nothing is left unresolved.
# An INF that still contains $TOKEN$ installs as a literal and fails in ways
# that look like a driver bug rather than a packaging one.
sed -e 's/\$ARCH\$/arm64/g' "$driver_dir/AppleAgxWddm.inx" > "$out/AppleAgxWddm.inf"
if grep -qE '\$[A-Za-z][A-Za-z0-9_]*\$' "$out/AppleAgxWddm.inf"; then
    print -u2 "AppleAgxWddm.inf contains unresolved stamp variables"
    grep -nE '\$[A-Za-z][A-Za-z0-9_]*\$' "$out/AppleAgxWddm.inf" >&2
    exit 1
fi

# The INF gate runs against the .inx; re-run it against the generated .inf so a
# substitution cannot break the UMD registration or re-enable the start mode.
python3 "$driver_dir/tests/check-inf-umd-registration.py" --inf "$out/AppleAgxWddm.inf"

(cd "$out" && shasum -a 256 AppleAgxWddm.sys AppleAgxWddm.inf > SHA256SUMS.txt)

print "built $out/AppleAgxWddm.sys"
print "built $out/AppleAgxWddm.inf"
