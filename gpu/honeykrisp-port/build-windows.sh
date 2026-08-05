#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

port=${0:A:h}
project_dir=${port:h:h}
mesa_source=${MESA_SOURCE:?set MESA_SOURCE}
mesa_pin=47c7d2f27d3718c43a4c8acee63d6883ecb0fe01
toolchains=${TOOLCHAINS:?set TOOLCHAINS}
build_root=${BUILD_ROOT:-$project_dir/build}
target=${1:-arm64}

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
        print -u2 "usage: $0 [arm64|x64]"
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
    print -u2 "Honeykrisp default AGXKMD device path was not applied"
    exit 3
}

export TOOLCHAINS=$toolchains
export PATH=$toolchains/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:$toolchains/mesa-clc-native/bin:$PATH
export PKG_CONFIG_LIBDIR=$spirv_prefix/lib/pkgconfig

args="-mno-ms-bitfields -iquote $port/overlay -include $port/overlay/ntagx_drm_compat.h -I$kmd/cores/kmd-uapi-core -I$kmd/cores/kmd-syncobj-core"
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
"$ninja" -C "$build_dir"

dll=$build_dir/src/asahi/vulkan/vulkan_asahi.dll
[[ -f $dll ]] || { print -u2 "missing Honeykrisp artifact: $dll"; exit 3; }

out=$build_root/honeykrisp-windows/$target
mkdir -p "$out/bin" "$out/icd" "$out/symbols"
cp "$dll" "$out/symbols/vulkan_asahi.unstripped.dll"
cp "$dll" "$out/bin/vulkan_asahi.dll"
"$strip" "$out/bin/vulkan_asahi.dll"
cp "$port/asahi_icd.json.in" "$out/icd/asahi_icd.json"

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
    print "Patches: 0004 through 0008, 0010 through 0013"
    print "KMD UAPI source: drivers/AppleAgxGpu/cores/kmd-uapi-core"
    print "Build kind: Honeykrisp production ICD (real KMD backend; no shim)"
} > "$out/BUILD-MANIFEST.txt"
(cd "$out" && shasum -a 256 \
    bin/vulkan_asahi.dll icd/asahi_icd.json \
    symbols/vulkan_asahi.unstripped.dll > SHA256SUMS.txt)

print "Honeykrisp Windows $target package built at $out"
cat "$out/SHA256SUMS.txt"
