#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# usage: build-windows.sh [arm64|x64] [agxkmd|d3dkmt]
#
# Two winsys backends are buildable from this one tree, and which one you get
# is an explicit choice, never a side effect:
#
#   agxkmd (DEFAULT)  patches 0004-0013.  The ICD opens the KMD's private
#                     \\.\AGXKMD ioctl node directly.  This is the
#                     configuration that has enumerated a physical device on
#                     J414s hardware ("Apple M2 Pro (G14S B1)", 2026-08-05),
#                     and it needs only AppleAgxGpu.sys started.
#
#   d3dkmt            patches 0004-0014.  The ICD goes through dxgkrnl
#                     (D3DKMTEnumAdapters2 / CreateAllocation2 /
#                     SubmitCommand), so Vulkan and D3D would share one
#                     allocator, one GPU VA regime and one handle namespace.
#                     It REQUIRES a functioning AppleAgxWddm render miniport;
#                     as of today that miniport's StartDevice still returns
#                     STATUS_NOT_IMPLEMENTED, so this build enumerates zero
#                     physical devices on hardware.  It is built, audited and
#                     packaged so the miniport has something to be tested
#                     against the moment it starts -- not because it works.
#
# Patch 0014 makes D3DKMT the *default* runtime path inside the ICD
# (NTAGX_DEVICE_PATH becomes the opt-in for the legacy node), which is why it
# is a separate build rather than an always-applied patch: applying it
# unconditionally would turn today's working Vulkan into non-working Vulkan.
set -euo pipefail

port=${0:A:h}
project_dir=${port:h:h}
mesa_source=${MESA_SOURCE:?set MESA_SOURCE}
mesa_pin=47c7d2f27d3718c43a4c8acee63d6883ecb0fe01
toolchains=${TOOLCHAINS:?set TOOLCHAINS}
build_root=${BUILD_ROOT:-$project_dir/build}
target=${1:-arm64}
winsys=${2:-${HONEYKRISP_WINSYS:-agxkmd}}

case $target in
    arm64)
        triple=aarch64-w64-mingw32
        cross_file=$port/cross-aarch64-windows.txt
        spirv_prefix=$toolchains/spirv-tools-aarch64-windows
        pe_machine=ARM64
        ;;
    x64)
        triple=x86_64-w64-mingw32
        cross_file=$port/cross-x86_64-windows.txt
        spirv_prefix=$toolchains/spirv-tools-x86_64-windows
        pe_machine=AMD64
        ;;
    *)
        print -u2 "usage: $0 [arm64|x64] [agxkmd|d3dkmt]"
        exit 2
        ;;
esac

wddm_core=$project_dir/drivers/AppleAgxWddm/core
case $winsys in
    agxkmd)
        out_component=honeykrisp-windows
        patch_summary="0004 through 0008, 0010 through 0013, 0015, 0016"
        build_kind="Honeykrisp production ICD (private \\\\.\\AGXKMD ioctl node; no shim)"
        ;;
    d3dkmt)
        out_component=honeykrisp-d3dkmt-windows
        patch_summary="0004 through 0008, 0010 through 0016"
        build_kind="Honeykrisp D3DKMT ICD (dxgkrnl; REQUIRES a working AppleAgxWddm miniport)"
        [[ -f $wddm_core/agxw_contract.h && -f $wddm_core/agxw_contract.c ]] || {
            print -u2 "missing AppleAgxWddm contract core: $wddm_core"
            exit 2
        }
        ;;
    *)
        print -u2 "usage: $0 [arm64|x64] [agxkmd|d3dkmt]"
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
    "$toolchains/mesa-clc-native/bin/mesa_clc"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

actual_pin=$(git -C "$mesa_source" rev-parse HEAD)
[[ $actual_pin == $mesa_pin ]] || {
    print -u2 "Mesa source is $actual_pin; required pin is $mesa_pin"
    exit 2
}

mkdir -p "$build_root"
# Keep the archive outside this repository.  `git apply` invoked from a
# subdirectory of a parent worktree silently skips paths that are not beneath
# that subdirectory, which would leave an unpatched Mesa tree while returning
# success.  A standalone temporary tree gives every patch its intended root.
scratch=$(mktemp -d /tmp/honeykrisp-mesa.XXXXXX)
cleanup() {
    if [[ ${KEEP_SCRATCH:-0} == 1 ]]; then
        print -u2 "preserving Honeykrisp scratch tree: $scratch"
        return
    fi
    case $scratch in
        /tmp/honeykrisp-mesa.*) rm -rf -- "$scratch" ;;
        *) print -u2 "refusing to remove unexpected scratch path: $scratch" ;;
    esac
}
trap cleanup EXIT INT TERM

git -C "$mesa_source" archive "$mesa_pin" | tar -xf - -C "$scratch"
for patch in "$port"/patches/000{4,5,6,7,8}-*.patch; do
    (cd "$scratch" && git apply "$patch")
done
(cd "$scratch" && git apply "$port/patches/0010-libagx-chip-include.patch")
(cd "$scratch" && git apply "$port/patches/0011-kmd-uapi-cross-property.patch")
(cd "$scratch" && git apply "$port/patches/0012-win-error-and-handle-safety.patch")
(cd "$scratch" && git apply "$port/patches/0013-win-gdi-wsi.patch")
# 0015 is applied to BOTH configurations: it checks allocation failures that
# were previously dereferenced unchecked, which is not backend-specific and is
# never the wrong thing to do.  It is independent of 0014 (disjoint files), so
# applying it first keeps the conditional below simple.
(cd "$scratch" && git apply "$port/patches/0015-shader-upload-alloc-diagnostics.patch")
(cd "$scratch" && git apply "$port/patches/0016-bo-and-submit-identity-logging.patch")
if [[ $winsys == d3dkmt ]]; then
    (cd "$scratch" && git apply "$port/patches/0014-winsys-d3dkmt.patch")
fi
rg -Fq "join_paths(meson.project_source_root(), 'src/asahi')" \
    "$scratch/src/asahi/libagx/meson.build" || {
    print -u2 "libagx src/asahi include fix was not applied"
    sed -n '32,48p' "$scratch/src/asahi/libagx/meson.build" >&2
    exit 3
}
rg -Fq "meson.get_external_property('ntagx_kmd_uapi_core')" \
    "$scratch/src/asahi/lib/meson.build" || {
    print -u2 "KMD UAPI cross property fix was not applied"
    exit 3
}
rg -Fq 'path = "\\\\.\\AGXKMD";' \
    "$scratch/src/asahi/vulkan/hk_physical_device_win.c" || {
    print -u2 "Honeykrisp AGXKMD device path was not applied"
    exit 3
}
# Assert which backend this tree will actually reach at runtime, not just
# which patches were applied.  The AGXKMD literal survives patch 0014 (it
# becomes the NTAGX_DEVICE_PATH opt-in), so it cannot distinguish the two
# configurations on its own.
if [[ $winsys == d3dkmt ]]; then
    rg -Fq 'agx_d3dkmt_enumerate_adapters' \
        "$scratch/src/asahi/vulkan/hk_physical_device_win.c" || {
        print -u2 "0014 applied but enumeration is not D3DKMT-shaped"
        exit 3
    }
else
    if rg -Fq 'agx_d3dkmt' "$scratch/src/asahi/vulkan/hk_physical_device_win.c"; then
        print -u2 "agxkmd build unexpectedly contains D3DKMT enumeration"
        exit 3
    fi
    rg -Fq 'if (!path)' "$scratch/src/asahi/vulkan/hk_physical_device_win.c" || {
        print -u2 "agxkmd build does not default to the AGXKMD node"
        exit 3
    }
fi

export TOOLCHAINS=$toolchains
export PATH=$toolchains/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:$toolchains/mesa-clc-native/bin:$PATH
export PKG_CONFIG_LIBDIR=$spirv_prefix/lib/pkgconfig

args="-mno-ms-bitfields -iquote $port/overlay -include $port/overlay/ntagx_drm_compat.h -I$kmd/cores/kmd-uapi-core -I$kmd/cores/kmd-syncobj-core"
# src/asahi/vulkan sources include the miniport contract too, and they are not
# covered by src/asahi/lib's include_directories(), so the D3DKMT build needs
# the contract core on the global include path as well.
if [[ $winsys == d3dkmt ]]; then
    args="$args -I$wddm_core"
fi
build_dir=$scratch/build-win-$target
resolved_cross_file=$scratch/cross-$target.txt
sed -e "s|[$]TOOLCHAINS|$toolchains|g" \
    -e "s|[$]NTAGX_KMD_UAPI_CORE|$kmd/cores/kmd-uapi-core|g" \
    "$cross_file" > "$resolved_cross_file"

configure_mesa() {
    "$meson" setup "$build_dir" "$scratch" --cross-file="$resolved_cross_file" \
        -Dvulkan-drivers=asahi -Dgallium-drivers= -Dplatforms=windows \
        -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
        -Dgles1=disabled -Dgles2=disabled -Dshared-glapi=disabled \
        -Dllvm=disabled -Dshared-llvm=disabled -Dzstd=disabled -Dvalgrind=disabled \
        -Dbuild-tests=false -Dtools= \
        -Dmesa-clc=system -Dprecomp-compiler=system \
        "-Dc_link_args=$winpthread" "-Dcpp_link_args=$winpthread" \
        "-Dc_args=$args" "-Dcpp_args=$args"
}

# llvm-mingw's trivial synchronization-library probe is intermittently
# observed to exit by signal on this host even though libsynchronization.a
# is present and the same link succeeds immediately afterward. Mesa's prior
# build log records this environmental failure; retry configuration twice.
attempt=1
until configure_mesa; do
    meson_log=$build_dir/meson-logs/meson-log.txt
    # Two shapes of the same environmental flakiness on this host: a probe
    # program that exits BY SIGNAL rather than with a status.  It was first
    # seen as llvm-mingw's synchronization-library probe; it has since also
    # been seen as `/usr/bin/bison --version` dying with SIGSEGV (status -11)
    # at meson.build:2258, on a bison that runs 5/5 times when tried by hand
    # immediately afterwards.  Retrying on the specific tool name would just
    # accumulate tool names, so match the signal-exit signature too.
    if [[ ! -f $meson_log ]] ||
       ! rg -q "C shared or static library 'synchronization' not found|Library synchronization found: NO|failed with status -[0-9]+" "$meson_log"; then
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
"$ninja" -C "$build_dir"

dll=$build_dir/src/asahi/vulkan/vulkan_asahi.dll
[[ -f $dll ]] || { print -u2 "missing Honeykrisp artifact: $dll"; exit 3; }

out=$build_root/$out_component/$target
mkdir -p "$out/bin" "$out/icd" "$out/symbols"
cp "$dll" "$out/symbols/vulkan_asahi.unstripped.dll"
cp "$dll" "$out/bin/vulkan_asahi.dll"
"$strip" "$out/bin/vulkan_asahi.dll"

# Render the ICD manifest.  The template carries a POSIX-shaped placeholder so
# that nothing can accidentally ship a POSIX path: the Vulkan loader only joins
# library_path with the manifest's own directory when the string contains the
# platform DIRECTORY_SYMBOL, which on Windows is '\', not '/'.  A path written
# with forward slashes therefore reaches LoadLibrary verbatim and fails with
# ERROR_INVALID_PARAMETER (87) -- measured on J414s on 2026-08-05, and visible
# in Vulkan-Loader's combine_manifest_directory_and_library_path().
#
# Set HONEYKRISP_ICD_LIBRARY_PATH to an absolute Windows path
# (C:\NTASI\...\bin\vulkan_asahi.dll) when the deployment root is known; the
# default keeps bin/ and icd/ siblings inside one relocatable bundle.  The
# substitution and the JSON escaping are done in Python, not sed, because a
# lone backslash in a JSON string is an escape sequence, so this file cannot
# be produced by naive text substitution without silently corrupting the path.
icd_library_path=${HONEYKRISP_ICD_LIBRARY_PATH:-'..\bin\vulkan_asahi.dll'}
python3 - "$port/asahi_icd.json.in" "$out/icd/asahi_icd.json" \
    "$icd_library_path" <<'PY'
import json
import sys

template_path, out_path, library_path = sys.argv[1:4]

if "/" in library_path:
    raise SystemExit(
        f"ICD library_path uses POSIX separators: {library_path!r}. "
        "The Vulkan loader only joins a relative library_path with the "
        "manifest's directory when it contains the platform DIRECTORY_SYMBOL, "
        "which is '\\' on Windows; a '/' path is handed to LoadLibrary "
        "verbatim and fails with ERROR_INVALID_PARAMETER (87).")
if "\\" not in library_path:
    raise SystemExit(
        f"ICD library_path is a bare filename: {library_path!r}. The loader "
        "would search the system library path instead of this bundle.")

template = open(template_path, encoding="utf-8").read()
rendered = template.replace(
    '"@ICD_LIBRARY_PATH@"', json.dumps(library_path))
if "@ICD_LIBRARY_PATH@" in rendered:
    raise SystemExit("asahi_icd.json.in has an unsubstituted placeholder")

# Parse what we are about to write, and check the round trip: this is the file
# the loader reads, so it has to be valid JSON whose decoded library_path is
# exactly the path we were asked for.
decoded = json.loads(rendered)["ICD"]["library_path"]
if decoded != library_path:
    raise SystemExit(
        f"ICD library_path did not survive JSON escaping: "
        f"{decoded!r} != {library_path!r}")

open(out_path, "w", encoding="utf-8").write(rendered)
PY

headers=$("$readobj" --file-headers --coff-exports "$out/bin/vulkan_asahi.dll")
[[ $headers == *"IMAGE_FILE_MACHINE_$pe_machine"* ]] || {
    print -u2 "vulkan_asahi.dll has the wrong PE machine"
    exit 3
}
export_count=$(print -r -- "$headers" | rg -c '^[[:space:]]+Name: ' || true)
[[ $export_count == 3 ]] || {
    print -u2 "vulkan_asahi.dll exports $export_count symbols; expected exactly three"
    exit 3
}
for symbol in vk_icdGetInstanceProcAddr vk_icdGetPhysicalDeviceProcAddr \
              vk_icdNegotiateLoaderICDInterfaceVersion; do
    print -r -- "$headers" | rg -q "^[[:space:]]+Name: $symbol$" || {
        print -u2 "missing ICD export: $symbol"
        exit 3
    }
done

imports=$("$objdump" -p "$out/bin/vulkan_asahi.dll")
unexpected_imports=$(print -r -- "$imports" |
    sed -n 's/^[[:space:]]*DLL Name: //p' |
    rg -vi '^(api-ms-win-[a-z0-9.-]+\.dll|KERNEL32\.dll|USER32\.dll|GDI32\.dll)$' || true)
if [[ -n $unexpected_imports ]]; then
    print -u2 "vulkan_asahi.dll has imports outside the reviewed Windows system allowlist:"
    print -u2 -- "$unexpected_imports"
    exit 3
fi

{
    print "Mesa commit: $mesa_pin"
    print "Architecture: $target ($triple)"
    print "Winsys backend: $winsys"
    print "Patches: $patch_summary"
    print "KMD UAPI source: drivers/AppleAgxGpu/cores/kmd-uapi-core"
    if [[ $winsys == d3dkmt ]]; then
        print "WDDM contract source: drivers/AppleAgxWddm/core"
    fi
    # -r: these two carry literal backslashes (\\.\AGXKMD, ..\bin\...), and
    # zsh's `print` would otherwise interpret \b and \v as escape sequences and
    # silently corrupt the record of what was built.
    print -r -- "Build kind: $build_kind"
    print -r -- "ICD library_path: $(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["ICD"]["library_path"])' "$out/icd/asahi_icd.json")"
} > "$out/BUILD-MANIFEST.txt"
(cd "$out" && shasum -a 256 \
    bin/vulkan_asahi.dll icd/asahi_icd.json \
    symbols/vulkan_asahi.unstripped.dll > SHA256SUMS.txt)

print "Honeykrisp Windows $target ($winsys) package built at $out"
cat "$out/BUILD-MANIFEST.txt"
cat "$out/SHA256SUMS.txt"
