#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
objdump=${LLVM_OBJDUMP:-/opt/homebrew/opt/llvm/bin/llvm-objdump}
out=${OUT_DIR:-$project_dir/build/apple-agx-gpu}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_version=${KMDF_VERSION:-1.33}
wdf_include=$wdk/Include/wdf/kmdf/$wdf_version
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/$wdf_version
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" "$objdump" \
    "$wdf_include/wdf.h" "$wdf_lib/wdfdriverentry.lib" \
    "$wdk_lib/ntoskrnl.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim" /I "$wdf_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
)
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /std:c11 /W4 /WX /kernel /GS-
    /guard:cf /Zl /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /clang:-Wno-language-extension-token /clang:-Wno-unused-parameter
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$driver/src/driver/acpi.c"
    "$driver/src/driver/completion.c"
    "$driver/src/driver/device.c"
    "$driver/src/driver/driver.c"
    "$driver/src/driver/event_memory.c"
    "$driver/src/driver/firmware.c"
    "$driver/src/driver/heap.c"
    "$driver/src/driver/ioctl.c"
    "$driver/src/driver/ioctl_gem.c"
    "$driver/src/driver/ioctl_params.c"
    "$driver/src/driver/ioctl_queue.c"
    "$driver/src/driver/ioctl_sync.c"
    "$driver/src/driver/ioctl_vm.c"
    "$driver/src/driver/objtable.c"
    "$driver/src/driver/power.c"
    "$driver/src/driver/publication.c"
    "$driver/src/driver/queue_memory.c"
    "$driver/src/driver/recovery.c"
    "$driver/src/driver/rtkit.c"
    "$driver/src/driver/startguard.c"
    "$driver/src/driver/submit.c"
    "$driver/src/driver/submission_memory.c"
    "$driver/src/driver/sync_wait.c"
    "$driver/src/driver/telemetry.c"
    "$driver/src/driver/timestamp_object.c"
    "$driver/src/driver/uat.c"
    "$driver/src/driver/vm_heap.c"
    "$driver/src/portable/agxkmd_dispatch.c"
    "$driver/src/portable/agxkmd_objtable.c"
    "$driver/src/portable/agxkmd_validate.c"
    "$driver/src/portable/agxkmd_t6020_params.c"
    "$driver/src/portable/agxkmd_async_submit.c"
    "$driver/cores/agx-dsd-core/agx_dsd.c"
    "$driver/cores/agx-bo-backing-core/agx_bo_backing.c"
    "$driver/cores/agx-sync-wait-core/agx_sync_wait.c"
    "$driver/cores/agx-time-core/agx_time.c"
    "$driver/cores/agx-timestamp-object-core/agx_timestamp_object.c"
    "$driver/cores/agx-timestamp-object-core/agx_timestamp_platform.c"
    "$driver/cores/agx-cmdstream-core/agx_cmdstream.c"
    "$driver/cores/agx-cmdstream-core/agx_channel_publish.c"
    "$driver/cores/agx-cmdstream-core/agx_publication_coordinator.c"
    "$driver/cores/agx-cmdstream-core/agx_transport_commit.c"
    "$driver/cores/agx-cmdstream-core/agx_completion_fifo.c"
    "$driver/cores/agx-cmdstream-core/agx_buffer_backing.c"
    "$driver/cores/agx-cmdstream-core/agx_buffer_growth.c"
    "$driver/cores/agx-cmdstream-core/agx_buffer_slot.c"
    "$driver/cores/agx-cmdstream-core/agx_event_backing.c"
    "$driver/cores/agx-cmdstream-core/agx_event_drain.c"
    "$driver/cores/agx-cmdstream-core/agx_event_completion.c"
    "$driver/cores/agx-cmdstream-core/agx_queue.c"
    "$driver/cores/agx-cmdstream-core/agx_queue_backing.c"
    "$driver/cores/agx-cmdstream-core/agx_notifier_threshold.c"
    "$driver/cores/agx-cmdstream-core/agx_queue_memory.c"
    "$driver/cores/agx-cmdstream-core/agx_queue_tpc.c"
    "$driver/cores/agx-cmdstream-core/agx_submit_plan.c"
    "$driver/cores/agx-cmdstream-core/agx_compute_work.c"
    "$driver/cores/agx-cmdstream-core/agx_render_work.c"
    "$driver/cores/agx-cmdstream-core/agx_heap.c"
    "$driver/cores/agx-cmdstream-core/agx_heap_set.c"
    "$driver/cores/agx-cmdstream-core/agx_submission_memory.c"
    "$driver/cores/agx-cmdstream-core/agx_submission_bindings.c"
    "$driver/cores/agx-cmdstream-core/agx_submission_materialize.c"
    "$driver/cores/agx-cmdstream-core/agx_submission_ring.c"
    "$driver/cores/agx-cmdstream-core/agx_submission_ring_publish.c"
    "$driver/cores/agx-cmdstream-core/agx_submission_retirement.c"
    "$driver/cores/agx-cmdstream-core/agx_submission_arm.c"
    "$driver/cores/agx-cmdstream-core/agx_submission_owner.c"
    "$driver/cores/agx-cmdstream-core/agx_vm_heap.c"
    "$driver/cores/agx-initdata-core/agx_initdata.c"
    "$driver/cores/agx-hwdata-iomap-core/agx_hwdata_iomap.c"
    "$driver/cores/agx-rtkit-transport-core/agx_rtkit_transport.c"
    "$driver/cores/agx-resource-core/agx_resource.c"
    "$driver/cores/agx-carveout-core/agx_carveout.c"
    "$driver/cores/agx-recovery-core/agx_recovery.c"
    "$driver/cores/agx-uat-core/agx_uat.c"
    "$driver/cores/apple-pmgr-core/apple_pmgr.c"
    "$driver/cores/agx-start-guard-core/agx_start_guard.c"
    "$driver/cores/kmd-syncobj-core/kmd_syncobj.c"
    "$driver/cores/kmd-uapi-core/kmd_uapi.c"
    "$driver/cores/agx-async-sync-core/agx_async_sync.c"
    "$project_dir/drivers/AppleRtkit/AppleAscCore.c"
    "$project_dir/drivers/AppleRtkit/AppleRtkitCore.c"
    "$project_dir/drivers/AppleRtkit/AppleRtkitRuntimeCore.c"
)
objects=()
for source in $sources; do
    relative=${source#$project_dir/}
    object=$out/${relative//\//_}
    object=${object%.c}.obj
    "$compiler" $flags $includes "/Fo$object" -- "$source"
    objects+=("$object")
done

uat_source="$driver/src/driver/uat.c"
uat_relative=${uat_source#$project_dir/}
uat_object=$out/${uat_relative//\//_}
uat_object=${uat_object%.c}.obj
uat_disassembly=$("$objdump" -d "$uat_object")
[[ $uat_disassembly == *$'tlbi\taside1os'* && $uat_disassembly == *$'dsb\tsy'* ]] || {
    print -u2 "uat.obj is missing the required TLBI ASIDE1OS + DSB SY sequence"
    exit 3
}

params_source="$driver/src/driver/ioctl_params.c"
params_relative=${params_source#$project_dir/}
params_object=$out/${params_relative//\//_}
params_object=${params_object%.c}.obj
params_disassembly=$("$objdump" -d "$params_object")
[[ $params_disassembly == *"CNTFRQ_EL0"* &&
   $params_disassembly == *"CNTPCT_EL0"* ]] || {
    print -u2 "ioctl_params.obj is missing the T6020 GET_TIME counter reads"
    exit 3
}

# pending_submissions is a live shared atomic, not ordinary cached storage.
# Verify that the actual ARM64 acquire/release implementation contains the
# exclusive load/store pair and explicit full ordering boundary it relies on.
submission_memory_source="$driver/src/driver/submission_memory.c"
submission_memory_relative=${submission_memory_source#$project_dir/}
submission_memory_object=$out/${submission_memory_relative//\//_}
submission_memory_object=${submission_memory_object%.c}.obj
submission_operation_disassembly=$("$objdump" -d --no-show-raw-insn \
    "$submission_memory_object")
[[ $submission_operation_disassembly == *$'ldaxr\t'* &&
   $submission_operation_disassembly == *$'stlxr\t'* &&
   $submission_operation_disassembly == *$'dmb\tsy'* ]] || {
    print -u2 "submission operation ownership is missing ARM64 atomic ordering"
    exit 3
}

# The firmware halt/resume handshake is only correct if the emitted code touches
# the exact fw_status offsets, in the exact order, that Asahi's recover() uses.
# Those offsets are RE'd (FwStatusFlags at +0x10 inside FwStatus: halt_count
# @0x10, halted @0x20, resume @0x30), and this project has been burned by
# trusting RE'd offsets in headers, so assert them in the machine code instead:
#   ldr <x>, [<x>, #0x10]  -> halt_count
#   ldr <w>, [<x>, #0x20]  -> halted
#   str <w>, [<x>, #0x20]  -> clear halted   (gpu.rs:1085)
#   str <w>, [<x>, #0x30]  -> set resume     (gpu.rs:1086, strictly after)
recovery_source="$driver/src/driver/recovery.c"
recovery_relative=${recovery_source#$project_dir/}
recovery_object=$out/${recovery_relative//\//_}
recovery_object=${recovery_object%.c}.obj
recovery_disassembly=$("$objdump" -d --no-show-raw-insn "$recovery_object")
recovery_clear_offset=$(grep -nE \
    'str[[:space:]]+w[0-9a-z]+, \[x[0-9]+, #0x20\]' \
    <<< "$recovery_disassembly" | sed -n '1s/:.*//p')
recovery_resume_offset=$(grep -nE \
    'str[[:space:]]+w[0-9a-z]+, \[x[0-9]+, #0x30\]' \
    <<< "$recovery_disassembly" | sed -n '1s/:.*//p')
grep -E 'ldr[[:space:]]+x[0-9]+, \[x[0-9]+, #0x10\]' \
    <<< "$recovery_disassembly" >/dev/null || {
    print -u2 "recovery.obj never reads fw_status.halt_count at +0x10"
    exit 3
}
grep -E 'ldr[[:space:]]+w[0-9a-z]+, \[x[0-9]+, #0x20\]' \
    <<< "$recovery_disassembly" >/dev/null || {
    print -u2 "recovery.obj never reads fw_status.halted at +0x20"
    exit 3
}
[[ -n $recovery_clear_offset && -n $recovery_resume_offset ]] || {
    print -u2 "recovery.obj is missing the fw_status halted/resume stores"
    exit 3
}
(( recovery_clear_offset < recovery_resume_offset )) || {
    print -u2 "recovery.obj stores resume (+0x30) before clearing halted (+0x20)"
    exit 3
}

"$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
    /section:.data,RWP /section:.pdata,RP /entry:FxDriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleAgxGpu.sys" \
    "/pdb:$out/AppleAgxGpu.pdb" $objects \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

sed -e 's/\$ARCH\$/arm64/g' -e "s/[$]KMDFVERSION[$]/$wdf_version/g" \
    "$driver/AppleAgxGpu.inx" > "$out/AppleAgxGpu.inf"
if rg -q '\$[A-Za-z][A-Za-z0-9_]*\$' "$out/AppleAgxGpu.inf"; then
    print -u2 "AppleAgxGpu.inf contains unresolved stamp variables"
    exit 3
fi

headers=$("$readobj" --file-headers --coff-imports "$out/AppleAgxGpu.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* && $headers == *"Name: WDFLDR.SYS"* ]] || {
    print -u2 "AppleAgxGpu architecture or KMDF import is invalid"
    exit 3
}
[[ $headers != *IMAGE_DLL_CHARACTERISTICS_TERMINAL_SERVER_AWARE* ]] || {
    print -u2 "AppleAgxGpu.sys is terminal-server aware; Windows rejects native images with this flag"
    exit 3
}

# A rebuild INVALIDATES any catalog sitting next to the binaries: this
# script cannot produce AppleAgxGpu.cat (MakeCat+SignTool run in the WinPE
# VM via tools/internal/driver/build-apple-agx-gpu-package.sh, which copies
# a fresh catalog in AFTER this script returns). Leaving the old one here
# is exactly the 0.10.0.0 failure: pnputil refused the package with the
# misleading "hash for the file is not present in the specified catalog"
# because the staged .cat still cataloged the previous binary. Removing it
# is fail-closed -- a package staged from this directory without re-running
# the packaging flow now fails with an OBVIOUS missing-catalog error
# instead of a tamper claim, and a stale catalog can never be shipped.
if [[ -f "$out/AppleAgxGpu.cat" ]]; then
    rm -f "$out/AppleAgxGpu.cat"
    print "NOTE: removed now-stale AppleAgxGpu.cat; run" \
        "tools/internal/driver/build-apple-agx-gpu-package.sh to re-catalog" \
        "before staging this package for pnputil."
fi

(cd "$out" && shasum -a 256 AppleAgxGpu.sys AppleAgxGpu.pdb \
    AppleAgxGpu.inf > SHA256SUMS.txt)
print "AppleAgxGpu ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
