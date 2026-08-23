#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Cross-build the D3D10 user-mode display driver -- Mesa's `d3d10umd` Gallium
# frontend -- for Windows on ARM64, from macOS.
#
# usage: build-windows.sh [arm64|x64] [softpipe|asahi]
#
#   softpipe (DEFAULT)  Mesa's software rasteriser.  No GPU, no miniport, no
#                       AGX code: the DLL is a complete, loadable D3D10 UMD
#                       whose only dependency is the D3D runtime.  Built first
#                       ON PURPOSE -- it separates "the Mesa port is broken"
#                       from "the miniport is broken", which are otherwise
#                       indistinguishable failures once the adapter exists.
#
#   asahi               The real target: Gallium `asahi` over the AGX GPU.
#                       BLOCKED, and deliberately fails closed -- see §"asahi"
#                       below and gpu/d3d10umd-port/README.md.
#
# llvmpipe is NOT an option here even though upstream prefers it: it needs an
# LLVM built for aarch64-w64-mingw32, and this host has none (the Honeykrisp
# cross file configures Mesa with -Dllvm=disabled for the same reason).
# softpipe is the same isolation experiment without the dependency.
#
# THE DLL NAME IS A COORDINATION POINT.  gallium-d3d10-dll-name defaults to
# `libgallium_d3d10`; it must equal the name in AppleAgxWddm.inx's
# UserModeDriverName strings and its CopyFiles, or step 1 of UMD loading
# resolves a file that is not in the driver store.  AuroraD3D11 is that name.
# One DLL serves D3D10 now and D3D11 later, so the name is version-neutral on
# purpose.  Do not change it here without telling the miniport owner first.
#
# Header staging follows umd/build-macos.sh's MEASURED recipe rather than a
# fresh derivation.  Two of its findings each cost a day to discover:
#   - do NOT stage winapifamily.h or d3d9types.h (mingw ships its own, and the
#     SDK's winapifamily.h pulls winpackagefamily.h, which mingw lacks);
#   - do NOT define WIN32_LEAN_AND_MEAN (20 `unknown type name 'NTSTATUS'`
#     errors out of d3dkmddi.h:1297 onwards).
set -euo pipefail

port=${0:A:h}
project_dir=${port:h:h}
mesa_source=${MESA_SOURCE:?set MESA_SOURCE}
mesa_pin=47c7d2f27d3718c43a4c8acee63d6883ecb0fe01
toolchains=${TOOLCHAINS:?set TOOLCHAINS}
build_root=${BUILD_ROOT:-$project_dir/build}
asahi_root=${AURORA_ASAHI_WORKSPACE:-$HOME/Developer/Asahi/windows-on-apple-silicon}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
target=${1:-arm64}
driver=${2:-${D3D10UMD_DRIVER:-softpipe}}

# Kept identical to the Honeykrisp ICD's name so the INF, the miniport and this
# build cannot drift; see the header comment.
dll_name=${D3D10UMD_DLL_NAME:-AuroraD3D11}

case $target in
    arm64)
        triple=aarch64-w64-mingw32
        cross_file=$project_dir/gpu/honeykrisp-port/cross-aarch64-windows.txt
        spirv_prefix=$toolchains/spirv-tools-aarch64-windows
        pe_machine=ARM64
        ;;
    x64)
        triple=x86_64-w64-mingw32
        cross_file=$project_dir/gpu/honeykrisp-port/cross-x86_64-windows.txt
        spirv_prefix=$toolchains/spirv-tools-x86_64-windows
        pe_machine=AMD64
        ;;
    *)
        print -u2 "usage: $0 [arm64|x64] [softpipe|asahi]"
        exit 2
        ;;
esac

case $driver in
    softpipe)
        gallium_drivers=softpipe
        out_component=d3d10umd-softpipe-windows
        build_kind="Mesa d3d10umd over softpipe (software rasteriser; no GPU, no miniport)"
        ;;
    asahi)
        # softpipe rides along because meson.build:826-831 refuses the
        # d3d10umd frontend outright unless a swrast driver is present:
        # "The d3d10umd state tracker requires gallium softpipe/llvmpipe."
        # d3d10_create_screen() picks between them at runtime, so keeping
        # softpipe also keeps a working software fallback in one DLL.
        gallium_drivers=asahi,softpipe
        out_component=d3d10umd-asahi-windows
        build_kind="Mesa d3d10umd over Gallium asahi (AGX GPU through D3DKMT)"
        ;;
    *)
        print -u2 "usage: $0 [arm64|x64] [softpipe|asahi]"
        exit 2
        ;;
esac

meson=$toolchains/mesa-venv/bin/meson
ninja=${NINJA:-/opt/homebrew/bin/ninja}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
objdump=${LLVM_OBJDUMP:-/opt/homebrew/opt/llvm/bin/llvm-objdump}
strip=${LLVM_STRIP:-$toolchains/llvm-mingw/bin/llvm-strip}
winpthread=$toolchains/llvm-mingw/$triple/lib/libwinpthread.a
kmd=$project_dir/drivers/AppleAgxGpu

for required in "$meson" "$ninja" "$readobj" "$objdump" "$strip" \
    "$winpthread" "$spirv_prefix/lib/pkgconfig/SPIRV-Tools.pc" \
    "$toolchains/mesa-clc-native/bin/mesa_clc" \
    "$wdk_include/um/d3d10umddi.h" "$sdk_include/shared/d3dkmthk.h" \
    "$sdk_include/um/dxgiddi.h"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

actual_pin=$(git -C "$mesa_source" rev-parse HEAD)
[[ $actual_pin == $mesa_pin ]] || {
    print -u2 "Mesa source is $actual_pin; required pin is $mesa_pin"
    exit 2
}

mkdir -p "$build_root"
scratch=$(mktemp -d /tmp/aurora-d3d10umd.XXXXXX)
cleanup() {
    if [[ ${KEEP_SCRATCH:-0} == 1 ]]; then
        print -u2 "preserving d3d10umd scratch tree: $scratch"
        return
    fi
    case $scratch in
        /tmp/aurora-d3d10umd.*) rm -rf -- "$scratch" ;;
        *) print -u2 "refusing to remove unexpected scratch path: $scratch" ;;
    esac
}
trap cleanup EXIT INT TERM

git -C "$mesa_source" archive "$mesa_pin" | tar -xf - -C "$scratch"

# The Honeykrisp patch series is what makes src/asahi build for Windows at all,
# so the asahi configuration needs it.  softpipe touches none of it.
if [[ $driver == asahi ]]; then
    for patch in "$port"/../honeykrisp-port/patches/000{4,5,6,7,8}-*.patch; do
        (cd "$scratch" && git apply "$patch")
    done
    for number in 0010 0011 0012 0013 0014; do
        (cd "$scratch" && git apply \
            "$port"/../honeykrisp-port/patches/$number-*.patch)
    done
fi
for patch in "$port"/patches/*.patch(N); do
    print "applying ${patch:t}"
    (cd "$scratch" && git apply "$patch")
done

# ---------------------------------------------------------------------------
# Stage the DDI headers mingw does not ship, where Mesa expects them.
# include/winddk/README.txt names the set; the two exclusions above are ours,
# measured.
# ---------------------------------------------------------------------------
for header in d3d10umddi.h d3dumddi.h \
    d3d10TokenizedProgramFormat.hpp \
    d3d11TokenizedProgramFormat.hpp \
    d3d12TokenizedProgramFormat.hpp; do
    cp "$wdk_include/um/$header" "$scratch/include/winddk/"
done
cp "$wdk_include/shared/d3dkmddi.h" "$scratch/include/winddk/"
for header in d3dkmthk.h d3dkmdt.h d3dukmdt.h; do
    cp "$sdk_include/shared/$header" "$scratch/include/winddk/"
done
for header in dxgiddi.h dxmini.h; do
    cp "$sdk_include/um/$header" "$scratch/include/winddk/"
done
# Mesa's README also lists these; mingw has dxgiformat/dxgitype, and wmidata.h
# is only reached through d3dkmddi.h's WMI section, so stage it if the SDK has
# one and let the compiler say so if it is needed and absent.
for header in wmidata.h; do
    [[ -f $sdk_include/shared/$header ]] &&
        cp "$sdk_include/shared/$header" "$scratch/include/winddk/"
done

export TOOLCHAINS=$toolchains
export PATH=$toolchains/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:$toolchains/mesa-clc-native/bin:$PATH
export PKG_CONFIG_LIBDIR=$spirv_prefix/lib/pkgconfig

args="-mno-ms-bitfields -Wno-unknown-pragmas -Wno-ignored-attributes"
if [[ $driver == asahi ]]; then
    args="$args -iquote $project_dir/gpu/honeykrisp-port/overlay"
    args="$args -include $project_dir/gpu/honeykrisp-port/overlay/ntagx_drm_compat.h"
    args="$args -I$kmd/cores/kmd-uapi-core -I$kmd/cores/kmd-syncobj-core"
    args="$args -I$project_dir/drivers/AppleAgxWddm/core"
fi

build_dir=$scratch/build-win-$target
resolved_cross_file=$scratch/cross-$target.txt
sed -e "s|[$]TOOLCHAINS|$toolchains|g" \
    -e "s|[$]NTAGX_KMD_UAPI_CORE|$kmd/cores/kmd-uapi-core|g" \
    "$cross_file" > "$resolved_cross_file"

configure_mesa() {
    "$meson" setup "$build_dir" "$scratch" --cross-file="$resolved_cross_file" \
        -Dgallium-d3d10umd=true \
        "-Dgallium-drivers=$gallium_drivers" \
        "-Dgallium-d3d10-dll-name=$dll_name" \
        -Dvulkan-drivers= -Dplatforms=windows \
        -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
        -Dgles1=disabled -Dgles2=disabled -Dshared-glapi=disabled \
        -Dllvm=disabled -Dshared-llvm=disabled -Dzstd=disabled -Dvalgrind=disabled \
        -Dbuild-tests=false -Dtools= \
        -Dmesa-clc=system -Dprecomp-compiler=system \
        "-Dc_link_args=$winpthread" "-Dcpp_link_args=$winpthread" \
        "-Dc_args=$args" "-Dcpp_args=$args"
}

# Same intermittent llvm-mingw 'synchronization' probe failure the Honeykrisp
# build works around; identical retry policy, identical fail-closed condition.
attempt=1
until configure_mesa; do
    meson_log=$build_dir/meson-logs/meson-log.txt
    if [[ ! -f $meson_log ]] ||
       ! rg -q "C shared or static library 'synchronization' not found|Library synchronization found: NO" "$meson_log"; then
        print -u2 "Mesa configuration failed with a deterministic error; not retrying"
        exit 3
    fi
    if (( attempt >= 3 )); then
        print -u2 "Mesa configuration failed after $attempt attempts"
        exit 3
    fi
    attempt=$((attempt + 1))
    print -u2 "Mesa configuration attempt failed; retrying ($attempt/3)"
    case $build_dir in
        "$scratch"/build-win-*) rm -rf -- "$build_dir" ;;
        *) print -u2 "refusing to remove unexpected build path: $build_dir"; exit 3 ;;
    esac
done
# FAIL CLOSED on the asahi configuration.
#
# targets/d3d10umd/meson.build:24 links only `driver_swrast` into the DLL --
# driver_asahi is referenced nowhere under targets/ or frontends/d3d10umd.  So
# asking ninja for the DLL alone would build, and succeed, and produce a
# software driver wearing an "asahi" label, which is worse than failing.  Build
# the Gallium asahi driver itself first, so the configuration is judged on
# whether the AGX driver compiles for Windows at all.  Today it does not: see
# README.md for the measured gap.  This is the evidence, not a formality.
if [[ $driver == asahi ]]; then
    "$ninja" -C "$build_dir" src/gallium/drivers/asahi/libasahi.a || {
        print -u2
        print -u2 "The Gallium asahi driver does not build for Windows."
        print -u2 "That is expected and is NOT the miniport's fault -- see"
        print -u2 "gpu/d3d10umd-port/README.md, section \"The asahi"
        print -u2 "configuration is blocked\".  The softpipe configuration is"
        print -u2 "the one to build today."
        exit 3
    }
    # Even if it ever links, the DLL must actually contain the AGX driver.
    print -u2 "libasahi.a built; the d3d10umd target still needs a"
    print -u2 "driver_asahi link and a d3d10_create_screen() seam that opens"
    print -u2 "through agx_d3dkmt_open_device().  Neither exists yet."
    exit 3
fi
"$ninja" -C "$build_dir" "src/gallium/targets/d3d10umd/$dll_name.dll"

dll=$build_dir/src/gallium/targets/d3d10umd/$dll_name.dll
[[ -f $dll ]] || { print -u2 "missing D3D10 UMD artifact: $dll"; exit 3; }

out=$build_root/$out_component/$target
mkdir -p "$out/bin" "$out/symbols"
cp "$dll" "$out/symbols/$dll_name.unstripped.dll"
cp "$dll" "$out/bin/$dll_name.dll"
"$strip" "$out/bin/$dll_name.dll"

headers=$("$readobj" --file-headers --coff-exports "$out/bin/$dll_name.dll")
[[ $headers == *"IMAGE_FILE_MACHINE_$pe_machine"* ]] || {
    print -u2 "$dll_name.dll has the wrong PE machine"
    exit 3
}
[[ $headers == *"IMAGE_FILE_DLL"* ]] || {
    print -u2 "$dll_name.dll is not a DLL"
    exit 3
}
# The two entry points the D3D runtime resolves by name after LoadLibrary'ing
# whatever UserModeDriverName pointed at.  Missing either one is an adapter
# that never binds a UMD, with no error anywhere.
for symbol in OpenAdapter10 OpenAdapter10_2; do
    print -r -- "$headers" | rg -q "^[[:space:]]+Name: $symbol\$" || {
        print -u2 "$dll_name.dll does not export $symbol"
        exit 3
    }
done

imports=$("$objdump" -p "$out/bin/$dll_name.dll" |
    sed -n 's/^[[:space:]]*DLL Name: //p' | sort -u)
if print -r -- "$imports" | rg -qi '^(libwinpthread|libgcc|libstdc\+\+|libc\+\+|libunwind)'; then
    print -u2 "$dll_name.dll has a non-system MinGW runtime dependency:"
    print -u2 -- "$imports"
    exit 3
fi
# A UMD must not import the D3D runtime that loads it.
if print -r -- "$imports" | rg -qi '^(d3d11|d3d10|d3d12|dxgi)\.dll$'; then
    print -u2 "$dll_name.dll imports the D3D runtime that is supposed to load it"
    exit 3
fi
print -r -- "$imports" > "$out/imports.txt"

{
    print "Aurora D3D10 user-mode display driver (Mesa d3d10umd)"
    print "Mesa commit: $mesa_pin"
    print "Architecture: $target ($triple)"
    print "Gallium driver: $gallium_drivers"
    print "DLL name: $dll_name.dll (must match AppleAgxWddm.inx UserModeDriverName)"
    print "WDK/SDK: 26100.6584 (Include/10.0.26100.0)"
    print -r -- "Build kind: $build_kind"
    if [[ $driver == asahi ]]; then
        print "Honeykrisp patches: 0004 through 0008, 0010 through 0014"
        print "Proof level: compiles, links, exports audited; NEVER loaded by a D3D runtime"
        print "Blocked on: AppleAgxWddm StartDevice (returns STATUS_NOT_IMPLEMENTED)"
    else
        print "Proof level: compiles, links, exports audited; not run on Windows"
        print "Blocked on: nothing -- this configuration needs no GPU and no miniport"
    fi
} > "$out/BUILD-MANIFEST.txt"
(cd "$out" && shasum -a 256 "bin/$dll_name.dll" "symbols/$dll_name.unstripped.dll" \
    imports.txt > SHA256SUMS.txt)

print "Aurora D3D10 UMD ($driver, $target) built at $out"
cat "$out/BUILD-MANIFEST.txt"
cat "$out/SHA256SUMS.txt"
