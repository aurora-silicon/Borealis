#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Aggregates the host tests of every portable module folded into this HAL
# extension: the AIC3 native-interrupt-controller track (aic3_layout,
# aic3_csrt_table, aic3_runtime) and the vGIC-under-m1n1's-EL2 track
# (vgic_lr_model, vgic_gicv3, vgic_acpi). Each module is built and run
# exactly as it was in its own WindowsASi seam; only the paths changed
# (modules now live one directory up from tests/).
#
# This script is the acceptance gate for drivers/AppleAic: it must PASS with
# no WDK, no UEFI, no MMIO -- pure host C.

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-aic-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2
    sources=""
    while [ "$#" -gt 0 ] && [ "$1" != "--" ]; do
        sources="$sources $root/$1"
        shift
    done
    [ "$#" -gt 0 ] && shift # drop the -- separator
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" $sources -o "$out/$name"
    "$out/$name"
}

build_only() {
    compiler=$1
    name=$2
    shift 2
    sources=""
    while [ "$#" -gt 0 ] && [ "$1" != "--" ]; do
        sources="$sources $root/$1"
        shift
    done
    [ "$#" -gt 0 ] && shift
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" $sources -o "$out/$name"
}

compiler=${CC:-cc}

echo "-- AIC1 T8103 native-controller track --"
build_and_run "$compiler" aic1 \
    aic1_layout.c aic1_platform.c aic1_runtime.c tests/test_aic1.c --
build_and_run "$compiler" aic1_csrt_table \
    aic_csrt_common.c aic1_layout.c aic1_platform.c aic1_csrt_table.c \
    tests/test_aic1_csrt_table.c --
build_only "$compiler" emit_aic1_csrt \
    aic_csrt_common.c aic1_platform.c aic1_csrt_table.c emit_aic1_csrt.c --

echo "-- AIC2 j316s native-controller track --"
build_and_run "$compiler" aic2 \
    aic2_layout.c aic2_platform.c aic2_runtime.c aic2_ipi.c \
    tests/test_aic2.c --
build_and_run "$compiler" aic2_csrt_table \
    aic_csrt_common.c aic2_layout.c aic2_platform.c aic2_csrt_table.c \
    tests/test_aic2_csrt_table.c --
build_and_run "$compiler" aic2_msi_lines \
    aic2_platform.c tests/test_aic2_msi_lines.c --
build_only "$compiler" emit_aic2_csrt \
    aic_csrt_common.c aic2_platform.c aic2_csrt_table.c emit_aic2_csrt.c --

echo "-- AIC3 native-controller track --"
build_and_run "$compiler" aic3_layout \
    aic3_layout.c aic3_platform.c tests/test_aic3_layout.c --
build_and_run "$compiler" aic3_csrt_table \
    aic_csrt_common.c aic3_layout.c aic3_platform.c aic3_csrt_table.c \
    tests/test_aic3_csrt_table.c --
build_and_run "$compiler" aic3_runtime \
    aic3_layout.c aic3_platform.c aic3_runtime.c tests/test_aic3_runtime.c --
build_only "$compiler" emit_aic3_csrt \
    aic_csrt_common.c aic3_platform.c aic3_csrt_table.c emit_aic3_csrt.c --

echo "-- generation-neutral native HAL contract --"
build_and_run "$compiler" aic_target \
    aic_target.c tests/test_aic_target.c --
build_and_run "$compiler" aic_forward_queue \
    aic_target.c tests/test_aic_forward_queue.c -- \
    -pthread
build_and_run "$compiler" aic_native \
    aic1_layout.c aic1_platform.c aic2_layout.c aic2_platform.c \
    aic3_layout.c aic3_platform.c aic_native.c tests/test_aic_native.c --
build_and_run "$compiler" aic_native_transport \
    aic_native_transport.c tests/test_aic_native_transport.c --
build_and_run "$compiler" aic_native_doorbell \
    aic_native_doorbell.c tests/test_aic_native_doorbell.c --
build_and_run "$compiler" aic_timer_priority_bridge \
    tests/test_aic_timer_priority_bridge.c --

echo "-- dynamic ntoskrnl resolution --"
build_and_run "$compiler" nt_kernel_resolve \
    nt_kernel_resolve.c tests/test_nt_kernel_resolve.c --
build_only "$compiler" nt_resolve_check \
    nt_kernel_resolve.c nt_resolve_check.c --

echo "-- vGIC-under-EL2 track --"
build_and_run "$compiler" vgic_lr_model \
    vgic_lr_model.c tests/test_vgic_lr_model.c --
build_and_run "$compiler" vgic_gicv3 \
    vgic_gicv3.c tests/test_vgic_gicv3.c --
build_and_run "$compiler" vgic_acpi \
    vgic_acpi.c tests/test_vgic_acpi.c --
build_only "$compiler" emit_vgic_acpi \
    vgic_acpi.c emit_vgic_acpi.c --

if command -v clang >/dev/null 2>&1; then
    echo "-- repeating under Clang ASan/UBSan --"
    build_and_run clang aic1-sanitize \
        aic1_layout.c aic1_platform.c aic1_runtime.c tests/test_aic1.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic1_csrt_table-sanitize \
        aic_csrt_common.c aic1_layout.c aic1_platform.c aic1_csrt_table.c \
        tests/test_aic1_csrt_table.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic2-sanitize \
        aic2_layout.c aic2_platform.c aic2_runtime.c aic2_ipi.c \
        tests/test_aic2.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic2_csrt_table-sanitize \
        aic_csrt_common.c aic2_layout.c aic2_platform.c aic2_csrt_table.c \
        tests/test_aic2_csrt_table.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic2_msi_lines-sanitize \
        aic2_platform.c tests/test_aic2_msi_lines.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic3_layout-sanitize \
        aic3_layout.c aic3_platform.c tests/test_aic3_layout.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic3_csrt_table-sanitize \
        aic_csrt_common.c aic3_layout.c aic3_platform.c aic3_csrt_table.c \
        tests/test_aic3_csrt_table.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic3_runtime-sanitize \
        aic3_layout.c aic3_platform.c aic3_runtime.c tests/test_aic3_runtime.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic_native-sanitize \
        aic1_layout.c aic1_platform.c aic2_layout.c aic2_platform.c \
        aic3_layout.c aic3_platform.c aic_native.c tests/test_aic_native.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic_native_transport-sanitize \
        aic_native_transport.c tests/test_aic_native_transport.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic_native_doorbell-sanitize \
        aic_native_doorbell.c tests/test_aic_native_doorbell.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic_timer_priority_bridge-sanitize \
        tests/test_aic_timer_priority_bridge.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic_target-sanitize \
        aic_target.c tests/test_aic_target.c -- \
        -fsanitize=address,undefined
    build_and_run clang aic_forward_queue-sanitize \
        aic_target.c tests/test_aic_forward_queue.c -- \
        -fsanitize=address,undefined -pthread
    build_and_run clang vgic_lr_model-sanitize \
        vgic_lr_model.c tests/test_vgic_lr_model.c -- \
        -fsanitize=address,undefined
    build_and_run clang vgic_gicv3-sanitize \
        vgic_gicv3.c tests/test_vgic_gicv3.c -- \
        -fsanitize=address,undefined
    build_and_run clang vgic_acpi-sanitize \
        vgic_acpi.c tests/test_vgic_acpi.c -- \
        -fsanitize=address,undefined
    build_and_run clang nt_kernel_resolve-sanitize \
        nt_kernel_resolve.c tests/test_nt_kernel_resolve.c -- \
        -fsanitize=address,undefined
fi

# --- real-kernel corpus gate ----------------------------------------------
# The synthetic tests above prove each matcher in isolation; only a real
# ntoskrnl.exe proves the matchers are unique against 11 MB of unrelated code.
# Point AURORA_NT_KERNEL_CORPUS at a directory of ntoskrnl.exe images (nested
# directories are searched) to run every one of them. Builds listed in
# nt_resolve_check's table are asserted field by field; any other build must
# still resolve cleanly and unambiguously.  Skipped, not failed, when no
# corpus is available, so the suite still runs on a machine without one.
corpus_dirs="${AURORA_NT_KERNEL_CORPUS:-}"
if [ -z "$corpus_dirs" ]; then
    # Every known location is searched, not just the first: the whole value of
    # this gate is running the resolver over more than one build.
    for candidate in \
        "$root/../../build/nt-kernel-corpus" \
        "$(cd "$root/../../.." && pwd)/../Asahi/windows-on-apple-silicon/artifacts/windows-kernel"
    do
        if [ -d "$candidate" ]; then
            corpus_dirs="$corpus_dirs $candidate"
        fi
    done
fi
found=0
for corpus in $corpus_dirs; do
    [ -d "$corpus" ] || continue
    # shellcheck disable=SC2044
    for kernel in $(find "$corpus" -iname 'ntoskrnl*.exe' | sort); do
        found=$((found + 1))
        "$out/nt_resolve_check" "$kernel"
    done
done
if [ "$found" -eq 0 ]; then
    printf 'nt-resolve: SKIP corpus gate (set AURORA_NT_KERNEL_CORPUS)\n'
else
    printf 'nt-resolve: %d kernel image(s) checked\n' "$found"
fi

# --- published-GSIV allocation proof --------------------------------------
# The set-level collision check above is everything knowable from inside the
# HAL.  The remaining rule -- a published GSIV must not be a real AIC line that
# some ADT node owns -- needs the device tree, so it lives in a script that
# parses the pinned capture.  No hardware is touched.  Skipped (not failed)
# when the private evidence capture is unavailable, so the suite still runs on
# a machine without it.
m1n1_proxyclient="${AURORA_M1N1_PROXYCLIENT:-$(cd "$root/../../.." && pwd)/m1n1/proxyclient}"
adt="${AURORA_ADT_PATH:-}"
if [ -d "$m1n1_proxyclient" ] && [ -n "$adt" ] && [ -r "$adt" ]; then
    PYTHONPATH="$m1n1_proxyclient" python3 \
        "$root/../../tools/verify-j414s-gsiv-allocation.py" "$adt"
else
    printf 'apple-gsiv: SKIP allocation proof (set AURORA_ADT_PATH)\n'
fi

echo "AppleAic: AIC1 + AIC2 + AIC3 + vGIC host tests passed"
