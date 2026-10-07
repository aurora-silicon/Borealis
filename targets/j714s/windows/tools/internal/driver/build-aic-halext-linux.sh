#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Cross-build HalExtAppleInterruptController.dll (the native Apple AIC HAL
# extension) on a Linux host, using clang targeting aarch64-pc-windows-msvc and
# lld-link.  This is the Linux analogue of build-aic2-halext-macos.sh; it exists
# so the extension can be built without a macOS/Windows host (e.g. the x1n1
# Windows-guest QEMU workspace).
#
# Toolchain: /usr/bin/clang (>=18) with clang-cl/lld-link, llvm-lib.  No WDK is
# installed; the required Windows headers/libs come from the two Microsoft
# NuGet packages the macOS build also pins:
#     Microsoft.Windows.WDK.ARM64   10.0.26100.6584  -> WDK_ROOT
#     Microsoft.Windows.SDK.CPP     10.0.26100.6584  -> SDK_ROOT
# Extract each .nupkg (a zip) so that <root>/Include/10.0.26100.0/... exists,
# i.e. WDK_ROOT=<extracted>/c and SDK_ROOT=<extracted>/c.
#
# Because the MS headers #include each other with inconsistent letter case
# (e.g. "DriverSpecs.h" while the file is driverspecs.h), which only works on a
# case-insensitive filesystem, this script first materialises a case-alias
# symlink overlay across the include roots (harmless on case-insensitive FS).
#
#   WDK_ROOT=... SDK_ROOT=... OUT_DIR=... build-aic-halext-linux.sh
#
# NTASI_ENABLE_NATIVE_FIQ is intentionally left undefined (AIC init only; the
# native-FIQ hvc .asm stub is not needed for this build).
set -euo pipefail

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=${AURORA_REPO_ROOT:-$(CDPATH= cd -- "$script_dir/../../.." && pwd)}
deps_root=${AURORA_ASAHI_WORKSPACE:-}
wdk=${WDK_ROOT:-${deps_root:+$deps_root/build/deps/wdk-arm64-26100.6584/package/c}}
sdk=${SDK_ROOT:-${deps_root:+$deps_root/build/deps/windows-sdk-cpp-26100.6584/package/c}}
out=${OUT_DIR:-$project_dir/build/qemu-aic2/package}
src=$project_dir/drivers/AicHal
aic=$project_dir/drivers/AppleAic
clang_compiler=${CLANG_COMPILER:-/usr/bin/clang}
linker=${LINKER:-/usr/bin/lld-link}
shim=$out/wdk-clang-include

enable_breakpoint_tracing=${NTASI_ENABLE_BREAKPOINT_TRACING:-0}
enable_qemu_mmio_tracing=${NTASI_ENABLE_QEMU_MMIO_TRACING:-0}
enable_qemu_ipi_doorbell=${NTASI_ENABLE_QEMU_IPI_DOORBELL:-$enable_qemu_mmio_tracing}
enable_flat_interrupt_targeting=${NTASI_AIC_FLAT_INTERRUPT_TARGETING:-0}
diag_skip_carrier_removal=${NTASI_DIAG_SKIP_CARRIER_REMOVAL:-0}
enable_sptm_aic=${NTASI_ENABLE_SPTM_AIC:-0}
enable_native_fiq=${NTASI_ENABLE_NATIVE_FIQ:-0}
native_fiq_all_cpus_ready=${NTASI_NATIVE_FIQ_ALL_CPUS_READY:-0}
native_fiq_eoi_probe=${NTASI_NATIVE_FIQ_EOI_PROBE:-0}
native_wfi_preserve=${NTASI_NATIVE_WFI_PRESERVE:-0}
native_ipi_probe=${NTASI_NATIVE_IPI_PROBE:-0}
irq_owner_trace=${NTASI_IRQ_OWNER_TRACE:-0}

for v in "$enable_breakpoint_tracing" "$enable_qemu_mmio_tracing" \
         "$enable_qemu_ipi_doorbell" "$enable_flat_interrupt_targeting" \
         "$diag_skip_carrier_removal" "$enable_sptm_aic" "$enable_native_fiq" "$native_fiq_all_cpus_ready" "$native_fiq_eoi_probe" "$native_wfi_preserve" "$native_ipi_probe" "$irq_owner_trace"; do
    case $v in 0|1) ;; *) echo "toggle values must be 0 or 1" >&2; exit 2 ;; esac
done

test -n "${wdk:-}" || { echo "set WDK_ROOT or AURORA_ASAHI_WORKSPACE" >&2; exit 2; }
test -n "${sdk:-}" || { echo "set SDK_ROOT or AURORA_ASAHI_WORKSPACE" >&2; exit 2; }

wdk_km=$wdk/Include/10.0.26100.0/km
for required in \
    "$clang_compiler" "$linker" "$wdk_km/nthalext.h" \
    "$wdk/Lib/10.0.26100.0/km/ARM64/halextlib.lib" \
    "$sdk/Include/10.0.26100.0/shared/driverspecs.h"; do
    [ -e "$required" ] || { echo "missing dependency: $required" >&2; exit 2; }
done

mkdir -p "$out" "$shim"

# wdm.h uses a token-paste (&##_variable) that clang -fms-compatibility rejects;
# shim a fixed copy exactly as the macOS build does.
cp "$wdk_km/wdm.h" "$shim/wdm.h"
sed -i 's/&##_variable/\&_variable/' "$shim/wdm.h"

# Case-alias overlay: for every #include seen across the WDK+SDK include roots,
# add a symlink for its exact-case spelling if only a different-case file exists.
python3 - "$wdk/Include/10.0.26100.0" "$sdk/Include/10.0.26100.0" <<'PY'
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
            except FileExistsError:
                pass
            except OSError:
                pass
print("case aliases:", made)
PY

flags=(
    --target=aarch64-pc-windows-msvc
    -fms-compatibility -fms-extensions
    -D_ARM64_ -D_WIN64
    -DNTASI_ENABLE_BREAKPOINT_TRACING="$enable_breakpoint_tracing"
    -DNTASI_ENABLE_QEMU_MMIO_TRACING="$enable_qemu_mmio_tracing"
    -DNTASI_ENABLE_QEMU_IPI_DOORBELL="$enable_qemu_ipi_doorbell"
    -DNTASI_AIC_FLAT_INTERRUPT_TARGETING="$enable_flat_interrupt_targeting"
    -DNTASI_DIAG_SKIP_CARRIER_REMOVAL="$diag_skip_carrier_removal"
    -DNTASI_ENABLE_SPTM_AIC="$enable_sptm_aic"
    -DNTASI_IRQ_OWNER_TRACE="$irq_owner_trace"
    -I "$shim"
    -I "$wdk_km/crt" -I "$wdk_km"
    -I "$wdk/Include/10.0.26100.0/shared"
    -I "$sdk/Include/10.0.26100.0/shared" -I "$sdk/Include/10.0.26100.0/ucrt"
    -I "$aic"
    -Wno-everything -O2 -fno-stack-protector -gcodeview -c
)
if [ "$enable_native_fiq" = 1 ]; then
    flags+=(-DNTASI_ENABLE_NATIVE_FIQ=1 -DNTASI_NATIVE_FIQ_ALL_CPUS_READY="$native_fiq_all_cpus_ready" -DNTASI_NATIVE_FIQ_EOI_PROBE="$native_fiq_eoi_probe" -DNTASI_NATIVE_WFI_PRESERVE="$native_wfi_preserve" -DNTASI_NATIVE_IPI_PROBE="$native_ipi_probe")
fi

for unit in HalExtAppleInterruptController aic1_layout aic2_layout aic3_layout \
            aic_native aic2_ipi aic_target; do
    case $unit in
        HalExtAppleInterruptController) input=$src/$unit.c ;;
        *) input=$aic/$unit.c ;;
    esac
    "$clang_compiler" "${flags[@]}" "$input" -o "$out/$unit.obj"
done

sptm_objects=()
if [ "$enable_native_fiq" = 1 ]; then
    "$clang_compiler" "${flags[@]}" "$src/HalExtNativeFiq.c" -o "$out/HalExtNativeFiq.obj"
    "$clang_compiler" "${flags[@]}" "$aic/aic_native_fiq.c" -o "$out/aic_native_fiq.obj"
    "$clang_compiler" --target=aarch64-pc-windows-msvc -c \
        "$src/HalExtNativeFiqHvc.S" -o "$out/HalExtNativeFiqHvc.obj"
    sptm_objects+=("$out/HalExtNativeFiq.obj" "$out/aic_native_fiq.obj" "$out/HalExtNativeFiqHvc.obj")
    if [ "$native_wfi_preserve" = 1 ]; then
        "$clang_compiler" --target=aarch64-pc-windows-msvc -c \
            "$src/HalExtNativeIdle.S" -o "$out/HalExtNativeIdle.obj"
        sptm_objects+=("$out/HalExtNativeIdle.obj")
    fi
fi
if [ "$enable_sptm_aic" = 1 ]; then
    "$clang_compiler" --target=aarch64-pc-windows-msvc -c \
        "$src/HalExtSptmAic.S" -o "$out/HalExtSptmAic.obj"
    sptm_objects+=("$out/HalExtSptmAic.obj")
fi

"$linker" \
    /dll /machine:arm64 /subsystem:native /nodefaultlib \
    /entry:HalExtensionInit /debug:full /timestamp:0 \
    "/pdb:$out/HalExtAppleInterruptController.pdb" \
    "/map:$out/HalExtAppleInterruptController.map" \
    /pdbaltpath:HalExtAppleInterruptController.pdb \
    "/def:$src/HalExtAppleInterruptController.def" \
    "/out:$out/HalExtAppleInterruptController.dll" \
    "$out/HalExtAppleInterruptController.obj" \
    "$out/aic1_layout.obj" "$out/aic2_layout.obj" \
    "$out/aic3_layout.obj" "$out/aic_native.obj" "$out/aic2_ipi.obj" \
    "$out/aic_target.obj" \
    "${sptm_objects[@]}" \
    "$wdk/Lib/10.0.26100.0/km/ARM64/halextlib.lib" \
    "$wdk/Lib/10.0.26100.0/km/ARM64/libcntpr.lib" \
    "$wdk/Lib/10.0.26100.0/km/ARM64/bufferoverflowfastfailk.lib"

cp "$src/HalExtAppleInterruptController.inf" "$out/"
headers=$(llvm-objdump -p "$out/HalExtAppleInterruptController.dll")
case $headers in
    *AddResourceGroup*) ;;
    *) echo 'missing AddResourceGroup export' >&2; exit 3 ;;
esac
file "$out/HalExtAppleInterruptController.dll"
sha256sum "$out/HalExtAppleInterruptController.dll" \
          "$out/HalExtAppleInterruptController.pdb"
