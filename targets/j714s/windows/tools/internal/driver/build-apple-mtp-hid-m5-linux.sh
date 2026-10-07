#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only OR MIT
#
# Cross-build AppleMtpHidM5.sys (ARM64 KMDF/VHF, J714s under x1n1) on a Linux
# host with clang-cl + lld-link against the pinned WDK/SDK NuGet payloads.
# Mirrors drivers/AppleMtpHid/build-macos.sh (compiler/linker flags) and
# build-aic-halext-linux.sh (case-alias overlay and wdm.h shim for a
# case-sensitive filesystem).
#
#   WDK_ROOT=... SDK_ROOT=... OUT_DIR=... build-apple-mtp-hid-m5-linux.sh
set -euo pipefail

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=${AURORA_REPO_ROOT:-$(CDPATH= cd -- "$script_dir/../../.." && pwd)}
deps_default=${WINDOWS_DEPS_ROOT:-$project_dir/build/deps}
wdk=${WDK_ROOT:-$deps_default/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$deps_default/windows-sdk-cpp-26100.6584/package/c}
out=${OUT_DIR:-$project_dir/build/apple-mtp-hid-m5}
driver=$project_dir/drivers/AppleMtpHidM5
compiler=${CLANG_CL:-/usr/bin/clang-cl}
assembler=${CLANG_COMPILER:-/usr/bin/clang}
linker=${LINKER:-/usr/bin/lld-link}
readobj=${LLVM_READOBJ:-/usr/bin/llvm-readobj}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$assembler" "$linker" "$readobj" \
    "$sdk_include/shared/vhf.h" "$wdk_lib/vhfkm.lib" \
    "$wdf_lib/wdfdriverentry.lib" "$wdk_include/km/wdm.h"; do
    [ -e "$required" ] || { echo "missing dependency: $required" >&2; exit 2; }
done

mkdir -p "$out" "$shim"
# wdm.h uses a token paste (&##_variable) clang -fms-compatibility rejects.
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i 's/&##_variable/\&_variable/' "$shim/wdm.h"

# Case-alias overlay: Microsoft headers include each other with inconsistent
# letter case, which only resolves on a case-insensitive filesystem.
python3 - "$wdk_include" "$sdk_include" "$wdf_include" <<'PY'
import os, re, sys
inc = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)[>"]', re.M)
dirs = set()
for r in sys.argv[1:]:
    for dp, _, _ in os.walk(r):
        dirs.add(dp)
idx = {}
for d in dirs:
    try:
        idx[d] = {n.lower(): n for n in os.listdir(d)}
    except OSError:
        idx[d] = {}
refs = set()
for r in sys.argv[1:]:
    for dp, _, fns in os.walk(r):
        for fn in fns:
            if not fn.lower().endswith(('.h', '.hpp', '.inl')):
                continue
            try:
                t = open(os.path.join(dp, fn), errors='ignore').read()
            except OSError:
                continue
            for m in inc.finditer(t):
                refs.add(os.path.basename(m.group(1)))
made = 0
for d in dirs:
    have = set(os.listdir(d)) if os.path.isdir(d) else set()
    for name in refs:
        if name in have:
            continue
        real = idx[d].get(name.lower())
        if real and real != name:
            try:
                os.symlink(real, os.path.join(d, name)); made += 1
            except (FileExistsError, OSError):
                pass
print("case aliases:", made)
PY

includes=(
    /I "$shim" /I "$wdf_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
)
diag=${APPLE_MTP_DIAGNOSTICS:-0}
[[ $diag == 0 || $diag == 1 ]] || { echo "APPLE_MTP_DIAGNOSTICS must be 0 or 1" >&2; exit 2; }
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /W4 /WX /kernel /GS-
    /guard:cf /Zl /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /clang:-Wno-microsoft-include /clang:-Wno-unknown-warning-option
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE "/DDBG=$diag"
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$project_dir/drivers/AppleMtpHid/AppleDockChannel.c"
    "$project_dir/drivers/AppleMtpHid/AppleMtpStream.c"
    "$project_dir/drivers/AppleMtpHid/AppleMtpProtocol.c"
    "$project_dir/drivers/AppleMtpHid/AppleMtpBootstrap.c"
    "$project_dir/drivers/AppleMtpHid/AppleMtpHid.c"
    "$project_dir/drivers/AppleSpiHid/AppleTrackpadPrecision.c"
    "$project_dir/drivers/AppleRtkit/AppleAscCore.c"
    "$project_dir/drivers/AppleRtkit/AppleRtkitCore.c"
    "$driver/AppleRtkitRuntimeCoreM5.c"
    "$driver/AppleX1n1Iommu.c"
    "$driver/AppleMtpCoproc.c"
    "$driver/AppleMtpHidM5Driver.c"
)
objects=()
for source in "${sources[@]}"; do
    object=$out/$(basename "${source%.*}").obj
    "$compiler" "${flags[@]}" "${includes[@]}" "/Fo$object" -- "$source"
    objects+=("$object")
done
"$assembler" --target=aarch64-pc-windows-msvc -c \
    "$driver/AppleX1n1Hvc.S" -o "$out/AppleX1n1Hvc.obj"
objects+=("$out/AppleX1n1Hvc.obj")

"$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
    /section:.data,RWP /section:.pdata,RP /entry:FxDriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleMtpHidM5.sys" \
    "/pdb:$out/AppleMtpHidM5.pdb" "${objects[@]}" \
    "$wdk_lib/vhfkm.lib" \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

sed 's/\$ARCH\$/arm64/g' "$driver/AppleMtpHidM5.inx" > "$out/AppleMtpHidM5.inf"
headers=$("$readobj" --file-headers --coff-imports "$out/AppleMtpHidM5.sys")
case $headers in
    *IMAGE_FILE_MACHINE_ARM64*) ;;
    *) echo "AppleMtpHidM5.sys is not an ARM64 image" >&2; exit 3 ;;
esac
case $headers in
    *"Name: WDFLDR.SYS"*) ;;
    *) echo "AppleMtpHidM5.sys lacks the KMDF loader import" >&2; exit 3 ;;
esac
sha256sum "$out/AppleMtpHidM5.sys" "$out/AppleMtpHidM5.pdb" \
    "$out/AppleMtpHidM5.inf" > "$out/SHA256SUMS.txt"
echo "AppleMtpHidM5 ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
