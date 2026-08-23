#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Cross-compile the Apple Touch ID biometric stack on macOS:
#
#   AppleMesaBio.sys            KMDF WBDI driver
#   AppleMesaBioAdapter.dll     WinBio Sensor/Engine/Storage plug-ins
#
# Modeled on drivers/AppleKbdBacklight/build-macos.sh (the KMDF template). Two
# differences worth knowing:
#
#   - MESA_BIO_ENABLE_SEP selects the backend. 0 (default) builds the stub
#     sensor and touches no hardware; 1 additionally compiles the touchid/ core
#     (mailbox, GenericTransfer, SBIO, xART) and the KMDF platform backing for
#     it. Build both — the stub build is what gets installed for bring-up, and
#     the SEP build is what proves the touchid tree still compiles in a kernel.
#
#   - the adapter DLL is user mode, so it builds against the SDK's um/ headers
#     and links no kernel libraries.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
repo_root=${project_dir:h}
touchid=$repo_root/touchid
asahi_root=${AURORA_ASAHI_WORKSPACE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-mesa-bio}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" \
    "$wdf_lib/wdfdriverentry.lib" "$wdk_lib/ntoskrnl.lib" \
    "$sdk_include/shared/winbio_ioctl.h" "$sdk_include/um/winbio_adapter.h"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a km_includes km_flags
km_includes=(
    /I "$shim" /I "$wdf_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
)
km_flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /W4 /WX /kernel /GS-
    /guard:cf /Zl /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)

build_driver() {
    variant=$1        # stub | sep
    sep_enabled=$2
    variant_out=$out/$variant
    mkdir -p "$variant_out"

    typeset -a includes sources objects
    includes=($km_includes)
    sources=(
        "$driver/AppleMesaBioCore.c"
        "$driver/AppleMesaBioStub.c"
        "$driver/AppleMesaBio.c"
    )
    if (( sep_enabled )); then
        includes+=(/I "$touchid/include" /I "$touchid/sep" /I "$touchid/sbio"
                   /I "$touchid/xart" /I "$touchid/mesa")
        sources+=(
            "$touchid/sep/sep_mailbox.c"
            "$touchid/sep/gt.c"
            "$touchid/sbio/sbio_client.c"
            "$touchid/xart/xart_client.c"
            "$driver/AppleMesaBioPlat.c"
            "$driver/AppleMesaBioSep.c"
        )
    fi

    objects=()
    for source in $sources; do
        object=$variant_out/${source:t:r}.obj
        "$compiler" $km_flags "/DMESA_BIO_ENABLE_SEP=$sep_enabled" \
            "-DTOUCHID_FREESTANDING=$sep_enabled" \
            $includes "/Fo$object" -- "$source"
        objects+=("$object")
    done

    "$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
        /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
        /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
        /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
        /section:.data,RWP /section:.pdata,RP /entry:FxDriverEntry \
        /debug:full /timestamp:0 "/out:$variant_out/AppleMesaBio.sys" \
        "/pdb:$variant_out/AppleMesaBio.pdb" $objects \
        "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
        "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
        "$wdk_lib/bufferoverflowfastfailk.lib" "$wdk_lib/ksecdd.lib"

    headers=$("$readobj" --file-headers --coff-imports "$variant_out/AppleMesaBio.sys")
    [[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
        print -u2 "AppleMesaBio.sys ($variant) is not ARM64"; exit 3
    }
    # A KMDF client MUST import the loader; if it stops doing so the INX's
    # KmdfService registration is silently wrong. Inverse of the check
    # AppleSdhc/build-macos.sh makes for its WDM filter.
    [[ $headers == *"Name: WDFLDR.SYS"* ]] || {
        print -u2 "AppleMesaBio.sys ($variant) does not import WDFLDR.SYS"; exit 3
    }
    print "  $variant: $variant_out/AppleMesaBio.sys"
}

build_adapter() {
    adapter=$driver/adapters
    adapter_out=$out/adapter

    #
    # The adapters are user mode, so they need windows.h, which needs the MSVC
    # user-mode CRT (vcruntime.h, excpt.h). The vendored workspace here carries
    # the WDK and the Windows SDK but no MSVC CRT — every other driver in this
    # repo is kernel mode, so nothing has needed one. Skip rather than fail:
    # a missing toolchain component is not a broken source tree.
    #
    # What is NOT skipped is the thing the adapter build would have proven — the
    # WBDI ABI transcription — because tests/WbdiAbiCheck.c checks that against
    # the SDK headers directly, with no CRT. Run tests/run-host-tests.sh.
    #
    if [[ ! -e $sdk_include/um/vcruntime.h ]]; then
        print "  adapter: SKIPPED (no MSVC user-mode CRT in this workspace;"
        print "           provision vcruntime.h/excpt.h, e.g. via xwin, to build it)"
        return 0
    fi

    mkdir -p "$adapter_out"

    typeset -a um_includes um_flags sources objects
    um_includes=(
        /I "$sdk_include/um" /I "$sdk_include/shared" /I "$sdk_include/ucrt"
        /I "$adapter" /I "$driver"
    )
    um_flags=(
        --target=aarch64-pc-windows-msvc /nologo /c /W4 /WX /GS-
        /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes
        /clang:-Wno-nonportable-include-path /clang:-Wno-pragma-pack
        /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
        /clang:-Wno-extra-tokens /clang:-Wno-missing-braces
        /D_ARM64_ /DARM64 /D_WIN64 /DWIN32_LEAN_AND_MEAN
        /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
    )
    sources=(
        "$adapter/AdapterCommon.c"
        "$adapter/SensorAdapter.c"
        "$adapter/EngineAdapter.c"
        "$adapter/StorageAdapter.c"
        "$driver/AppleMesaBioCore.c"
    )
    objects=()
    for source in $sources; do
        object=$adapter_out/${source:t:r}.obj
        "$compiler" $um_flags $um_includes "/Fo$object" -- "$source"
        objects+=("$object")
    done
    print "  adapter: objects at $adapter_out (link needs the arm64 um import libs)"
}

print "AppleMesaBio ARM64 build"
build_driver stub 0
build_driver sep 1
build_adapter

sed 's/\$ARCH\$/arm64/g' "$driver/AppleMesaBio.inx" > "$out/AppleMesaBio.inf"

shasum -a 256 "$out/stub/AppleMesaBio.sys" "$out/sep/AppleMesaBio.sys" \
    "$out/AppleMesaBio.inf" > "$out/SHA256SUMS.txt"
print "built at $out"
cat "$out/SHA256SUMS.txt"
