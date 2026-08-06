#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Cross-build the Aurora D3D11 user-mode display driver for Windows on ARM64
# from macOS.
#
# Toolchain choice: llvm-mingw, matching every other *user-mode* Windows
# artifact in this project (Honeykrisp ICD, DXVK, vkd3d-proton).  The kernel
# drivers use clang-cl/aarch64-pc-windows-msvc instead, but a UMD is an
# ordinary user-mode DLL and llvm-mingw gives it the same CRT and the same
# proven cross-file shape as gpu/dxvk-port and gpu/vkd3d-port.
#
# MEASURED 2026-08-05: llvm-mingw 20260616 (clang 22.1.8) compiles
# d3d10umddi.h with D3D11DDI_MINOR_HEADER_VERSION 3 against the pinned WDK
# 26100.6584 + SDK 26100.6584 headers, once those headers are staged onto the
# include path.  mingw-w64 does NOT ship any of d3d10umddi.h, d3dkmthk.h,
# d3dkmdt.h, d3dukmdt.h, d3dkmddi.h, dxgiddi.h or dxmini.h, so the staging step
# below is mandatory and is not an optimisation.
#
# Mesa's src/gallium/targets/d3d10umd/README.md documents the same header list
# for the same SDK/DDK version (10.0.26100.0) -- this staging is the upstream
# recipe, not an Aurora invention.
#
# Two SDK headers are deliberately NOT staged even though d3d10umddi.h pulls
# them in: winapifamily.h and d3d9types.h.  mingw ships its own, and shadowing
# them breaks windows.h (the SDK's winapifamily.h includes winpackagefamily.h,
# which mingw does not have).

set -euo pipefail

port=${0:A:h}
project_dir=${port:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:-${ASI_ASAHI_WORKSPACE:-$HOME/Developer/Asahi/windows-on-apple-silicon}}
build_root=${BUILD_ROOT:-$project_dir/build}
toolchains=${TOOLCHAINS:-$HOME/Toolchains}

wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0

triple=aarch64-w64-mingw32
cc=${CC:-$toolchains/llvm-mingw/bin/$triple-clang}
strip=${LLVM_STRIP:-$toolchains/llvm-mingw/bin/llvm-strip}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}

out=$build_root/aurora-umd
gen=$port/ddi/aurora_devicefuncs_gen.inc

for required in "$cc" "$strip" "$readobj" \
    "$wdk_include/um/d3d10umddi.h" \
    "$sdk_include/shared/d3dkmthk.h" \
    "$sdk_include/um/dxgiddi.h"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

# ---------------------------------------------------------------------------
# 1. The generated device-function table must match the pinned header exactly.
#    Checked before compiling so a WDK bump is a clear error here rather than a
#    confusing type error 150 lines into a generated file.
# ---------------------------------------------------------------------------
python3 "$port/tools/gen-devicefuncs.py" \
    --header "$wdk_include/um/d3d10umddi.h" \
    --output "$gen" --check || {
        print -u2 "aurora_devicefuncs_gen.inc is stale for WDK 26100.6584"
        print -u2 "regenerate: umd/tools/gen-devicefuncs.py --header \\"
        print -u2 "    $wdk_include/um/d3d10umddi.h --output $gen"
        exit 3
    }

# ---------------------------------------------------------------------------
# 2. Stage the DDI headers mingw does not ship.
# ---------------------------------------------------------------------------
rm -rf -- "$out"
mkdir -p "$out/winddk" "$out/obj"

for header in d3d10umddi.h d3dumddi.h \
    d3d10TokenizedProgramFormat.hpp \
    d3d11TokenizedProgramFormat.hpp \
    d3d12TokenizedProgramFormat.hpp; do
    cp "$wdk_include/um/$header" "$out/winddk/"
done
cp "$wdk_include/shared/d3dkmddi.h" "$out/winddk/"
for header in d3dkmthk.h d3dkmdt.h d3dukmdt.h; do
    cp "$sdk_include/shared/$header" "$out/winddk/"
done
for header in dxgiddi.h dxmini.h; do
    cp "$sdk_include/um/$header" "$out/winddk/"
done

# ---------------------------------------------------------------------------
# 3. Compile.
# ---------------------------------------------------------------------------
cflags=(
    -std=c11
    -O2
    -fno-strict-aliasing
    -Wall -Wextra -Werror
    # The WDK headers are MSVC-oriented; these diagnostics fire on the headers
    # themselves, not on Aurora code, and cannot be fixed here.  Mesa's
    # src/gallium/frontends/d3d10umd/meson.build:5-7 suppresses the same
    # -Wunknown-pragmas for the same reason.
    -Wno-unknown-pragmas
    -Wno-ignored-attributes
    -Wno-microsoft-enum-forward-reference
    # NOTE: WIN32_LEAN_AND_MEAN must NOT be defined.  MEASURED: with it, 20
    # `unknown type name 'NTSTATUS'` errors come out of d3dkmddi.h:1297 and
    # onwards, because mingw only reaches its NTSTATUS typedef through the
    # full windows.h chain.  Mesa papers over this in
    # include/winddk/winddk_compat.h:150-151 with `#define NTSTATUS LONG`;
    # pulling in the real declaration is preferable to redefining an OS type.
    -D_WIN32_WINNT=0x0A00
    -DNTDDI_VERSION=0x0A000010
    -I"$out/winddk"
    -I"$port/core"
    -I"$port/ddi"
)

sources=(
    "$port/core/aurora_umd_ddi.c"
    "$port/core/aurora_umd_format.c"
    "$port/core/aurora_umd_objsize.c"
    "$port/ddi/aurora_trap.c"
    "$port/ddi/aurora_adapter.c"
    "$port/ddi/aurora_device.c"
    "$port/ddi/aurora_devicefuncs.c"
    "$port/ddi/aurora_dxgi.c"
)

objects=()
for source in "$sources[@]"; do
    object=$out/obj/${source:t:r}.o
    "$cc" "$cflags[@]" -c "$source" -o "$object"
    objects+=("$object")
done

# The .def file is the export contract; --kill-at keeps the ARM64 names
# undecorated, matching what d3d11.dll resolves by GetProcAddress.
"$cc" -shared -o "$out/AuroraD3D11.dll" "$objects[@]" \
    "$port/ddi/AuroraD3D11.def" \
    -Wl,--kill-at \
    -lkernel32

cp "$out/AuroraD3D11.dll" "$out/AuroraD3D11.unstripped.dll"
"$strip" --strip-all "$out/AuroraD3D11.dll"

# ---------------------------------------------------------------------------
# 3b. The Milestone 0 harness (umd/probe).  Built alongside the driver because
#     it is the only thing that can currently exercise it, and because it must
#     be compiled against the same pinned DDI headers to agree on the ABI.
#     Stage A imports kernel32 only, so it runs in the WinPE ARM64 image this
#     project already boots in QEMU; Stage B resolves d3d11.dll lazily and
#     SKIPs where the D3D runtime is absent.
# ---------------------------------------------------------------------------
"$cc" "$cflags[@]" -c "$port/probe/aurora_ddiprobe.c" \
    -o "$out/obj/aurora_ddiprobe.o"
"$cc" -o "$out/aurora-ddiprobe.exe" "$out/obj/aurora_ddiprobe.o" \
    "$out/obj/aurora_umd_ddi.o" -lkernel32
cp "$out/aurora-ddiprobe.exe" "$out/aurora-ddiprobe.unstripped.exe"
"$strip" --strip-all "$out/aurora-ddiprobe.exe"

# ---------------------------------------------------------------------------
# 4. Audit the produced PE.  A UMD that is the wrong architecture, or that is
#    missing an entry point, fails at LoadLibrary time inside every D3D
#    application on the machine -- so these are checked here, not on the guest.
# ---------------------------------------------------------------------------
headers=$("$readobj" --file-headers "$out/AuroraD3D11.dll")
[[ $headers == *"IMAGE_FILE_MACHINE_ARM64"* ]] || {
    print -u2 "AuroraD3D11.dll is not ARM64"
    exit 3
}
[[ $headers == *"IMAGE_FILE_DLL"* ]] || {
    print -u2 "AuroraD3D11.dll is not a DLL"
    exit 3
}

exports=$("$readobj" --coff-exports "$out/AuroraD3D11.dll")
for symbol in OpenAdapter10 OpenAdapter10_2; do
    print -r -- "$exports" | grep -q "Name: $symbol\$" || {
        print -u2 "AuroraD3D11.dll does not export $symbol"
        exit 3
    }
done

probe_headers=$("$readobj" --file-headers "$out/aurora-ddiprobe.exe")
[[ $probe_headers == *"IMAGE_FILE_MACHINE_ARM64"* ]] || {
    print -u2 "aurora-ddiprobe.exe is not ARM64"
    exit 3
}
# Stage A must stay runnable where there is no D3D runtime at all, so a static
# import of d3d11.dll or dxgi.dll is a bug, not a detail.
probe_imports=$("$readobj" --coff-imports "$out/aurora-ddiprobe.exe")
if print -r -- "$probe_imports" | grep -qiE "Name: (d3d11|dxgi|d3d10)"; then
    print -u2 "aurora-ddiprobe.exe statically imports the D3D runtime;"
    print -u2 "stage A must resolve it lazily so WinPE can run the probe"
    exit 3
fi

(cd "$out" && shasum -a 256 AuroraD3D11.dll AuroraD3D11.unstripped.dll \
    aurora-ddiprobe.exe aurora-ddiprobe.unstripped.exe > SHA256SUMS.txt)

# ---------------------------------------------------------------------------
# 5. Backend provenance -- a GATE, not a comment.
#
#    The manifest's Backend line is *emitted by the verifier*, which derives it
#    from the binary.  This script cannot state a backend; it can only ask, and
#    a mismatch fails the build.
#
#    This exists because a sibling build shipped a manifest reading "Gallium
#    asahi (AGX GPU through D3DKMT)" for a DLL that was softpipe: the target
#    linked only driver_swrast, so the asahi driver was never compiled and the
#    build still exited 0.  The defect was not the wrong string -- it was that
#    the claim and the artifact had independent sources of truth.  Here they do
#    not.
#
#    AURORA_UMD_BACKEND is what this build believes it produced.  It is `none`
#    while every render entry point is a trap; it becomes a real backend only
#    when one is actually linked, and the verifier is what decides whether that
#    is true.
# ---------------------------------------------------------------------------
backend=${AURORA_UMD_BACKEND:-none}
backend_line=$(python3 "$port/tools/verify-backend-provenance.py" \
    "$out/AuroraD3D11.dll" --claim "$backend" \
    --unstripped "$out/AuroraD3D11.unstripped.dll" \
    --emit-manifest-line 2>&1 >/dev/null) || {
        # Re-run for the diagnosis; `|| true` because set -e would otherwise
        # kill the shell here with the verifier's status before the
        # deliberate exit below.
        python3 "$port/tools/verify-backend-provenance.py" \
            "$out/AuroraD3D11.dll" --claim "$backend" \
            --unstripped "$out/AuroraD3D11.unstripped.dll" >&2 || true
        print -u2 "refusing to write a manifest that misdescribes the artifact"
        exit 3
    }

{
    print "Aurora D3D11 user-mode display driver"
    print "Architecture: ARM64 (aarch64-w64-mingw32)"
    print "WDK:          26100.6584 (Include/10.0.26100.0)"
    print "SDK:          26100.6584 (Include/10.0.26100.0)"
    print "DDI headers:  D3D10DDI_MINOR_HEADER_VERSION 2, D3D11DDI_MINOR_HEADER_VERSION 3"
    print -r -- "$backend_line"
    print "Proof level:  compiles, links, exports audited; NEVER loaded by a D3D runtime"
    print "Blocked on:   WDDM render miniport (see umd/README.md)"
} > "$out/BUILD-MANIFEST.txt"

print "Aurora UMD built at $out"
cat "$out/BUILD-MANIFEST.txt"
