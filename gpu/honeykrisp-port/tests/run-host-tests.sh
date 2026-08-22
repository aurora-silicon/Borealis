#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for the Honeykrisp Windows port's D3DKMT winsys.
#
# Shape matches umd/tests/run-host-tests.sh: each suite is a standalone main()
# compiled with strict warnings and run immediately, then re-built and re-run
# under ASan/UBSan when clang is available.
#
# The sources under test live inside a Mesa patch, not in this repository, so
# this script materialises them by extracting the new files straight out of
# patches/0014-winsys-d3dkmt.patch. That needs no Mesa checkout and no
# toolchain: the whole point of agx_d3dkmt_core.{h,c} having no Mesa, no
# Windows and no generated-header dependency is that its rules can be tested
# here, natively, with no GPU and no miniport.
#
# Two suites:
#
#   1. agx_d3dkmt_core -- the four places the AGX and WDDM models genuinely
#      differ (handle spaces, VM_BIND translation, binary-syncobj epochs over
#      monotonic fences, absolute-to-relative timeouts) plus the kernel
#      carve-out in the middle of the user VA window. Linked against
#      drivers/AppleAgxWddm/core/agxw_contract.c so the UMD-side blobs are
#      validated by the same code the miniport runs.
#
#   2. agx_d3dkmt ABI conformance -- CONDITIONAL. Compiles the vendored
#      D3DKMT declarations alongside the REAL Windows SDK headers under the
#      aarch64-w64-mingw32 cross compiler and static_asserts every size and
#      offset pairwise. Needs llvm-mingw and a Windows SDK; skips loudly
#      otherwise.
#
# What CANNOT be tested here, and is honestly out of reach until the miniport
# exists: every actual D3DKMT call. agx_device_d3dkmt.c and agx_sync_d3dkmt.c
# are checked at *compile* time only, by gpu/honeykrisp-port/build-windows.sh.

set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
port=$(dirname "$here")
project_dir=$(dirname "$(dirname "$port")")
wddm_core=${AGXW_CONTRACT_CORE:-$project_dir/drivers/AppleAgxWddm/core}
patch=$port/patches/0014-winsys-d3dkmt.patch
external_patch=$port/patches/0035-asahi-add-D3DKMT-Win32-external-memory.patch
reservation_patch=$port/patches/0036-align-D3DKMT-GPUVA-reservations.patch
close_patch=$port/patches/0046-close-D3DKMT-winsys-on-device-teardown.patch
attachment_patch=$port/patches/0047-hk-fragment-attachment-hints.patch
nopreamble_patch=$port/patches/0048-honor-nopreamble-for-internal-shaders.patch
attachment_log_patch=$port/patches/0049-log-fragment-attachment-debug.patch
local_allocation_patch=$port/patches/0050-import-borrowed-local-D3DKMT-allocation.patch
imadshl_patch=$port/patches/0051-lower-out-of-domain-imadshl.patch
uvs_patch=$port/patches/0052-upconvert-16bit-uvs-outputs.patch
descriptor_pool_patch=$port/patches/0053-fix-descriptor-pool-preinit-cleanup.patch
parallel_copy_patch=$port/patches/0054-heap-agx-parallel-copy-context.patch
usc_wx_patch=$port/patches/0055-map-USC-read-execute-on-D3DKMT.patch
luid_patch=$port/patches/0056-publish-D3DKMT-adapter-LUID.patch
write_set_patch=$port/patches/0057-publish-nonshader-write-sets.patch
shader_write_set_patch=$port/patches/0058-publish-general-shader-write-sets.patch
scanout_stride_patch=$port/patches/0059-honor-exact-Aurora-scanout-stride.patch
usc_guard_patch=$port/patches/0060-guard-D3DKMT-USC-policy.patch
cpu_publish_patch=$port/patches/0061-publish-CPU-written-executables.patch
bg_eot_entry_patch=$port/patches/0062-use-main-offset-for-BG-EOT-shaders.patch
bg_eot_log_patch=$port/patches/0063-log-BG-EOT-upload-identity.patch
read_set_patch=$port/patches/0064-publish-complete-CPU-read-set.patch
bounded_disasm_patch=$port/patches/0065-bound-AGX-disassembler-input.patch
native_staging_patch=$port/patches/0066-publish-native-staging-read-range.patch
absolute_usc_patch=$port/patches/0067-keep-absolute-USC-read-addresses.patch
wait_alias_patch=$port/patches/0068-fix-D3DKMT-CPU-wait-aliasing.patch
va_wait_patch=$port/patches/0080-use-synchronous-VA-fence-wait.patch
scanout_donor_patch=$port/patches/0072-mark-Aurora-scanout-donor-BO.patch
shared_semantics_patch=$port/patches/0073-distinguish-shared-from-shareable-BOs.patch
geometry_heap_patch=$port/patches/0081-propagate-geometry-heap-allocation-failures.patch
read_set_cache_patch=$port/patches/0083-cache-submit-readset-membership.patch
empty_submit_sync_patch=$port/patches/0084-fix-empty-submit-sync-transfer.patch
signal_only_submit_patch=$port/patches/0085-complete-signal-only-empty-submit-on-cpu.patch
real_submit_output_patch=$port/patches/0087-validate-real-submit-output-fences.patch
real_submit_retire_remove_patch=$port/patches/0088-remove-real-submit-retire-poison.patch
signal_only_binary_patch=$port/patches/0089-signal-binary-empty-submit-output.patch
dynamic_uma_budget_patch=$port/patches/0090-restore-dynamic-UMA-memory-budget.patch

[ -f "$patch" ] || { echo "missing $patch" >&2; exit 2; }
[ -f "$external_patch" ] || { echo "missing $external_patch" >&2; exit 2; }
[ -f "$reservation_patch" ] || { echo "missing $reservation_patch" >&2; exit 2; }
[ -f "$close_patch" ] || { echo "missing $close_patch" >&2; exit 2; }
[ -f "$attachment_patch" ] || { echo "missing $attachment_patch" >&2; exit 2; }
[ -f "$nopreamble_patch" ] || { echo "missing $nopreamble_patch" >&2; exit 2; }
[ -f "$attachment_log_patch" ] || { echo "missing $attachment_log_patch" >&2; exit 2; }
[ -f "$local_allocation_patch" ] || { echo "missing $local_allocation_patch" >&2; exit 2; }
[ -f "$imadshl_patch" ] || { echo "missing $imadshl_patch" >&2; exit 2; }
[ -f "$uvs_patch" ] || { echo "missing $uvs_patch" >&2; exit 2; }
[ -f "$descriptor_pool_patch" ] || { echo "missing $descriptor_pool_patch" >&2; exit 2; }
[ -f "$parallel_copy_patch" ] || { echo "missing $parallel_copy_patch" >&2; exit 2; }
[ -f "$usc_wx_patch" ] || { echo "missing $usc_wx_patch" >&2; exit 2; }
[ -f "$luid_patch" ] || { echo "missing $luid_patch" >&2; exit 2; }
[ -f "$write_set_patch" ] || { echo "missing $write_set_patch" >&2; exit 2; }
[ -f "$shader_write_set_patch" ] || {
    echo "missing $shader_write_set_patch" >&2
    exit 2
}
[ -f "$scanout_stride_patch" ] || {
    echo "missing $scanout_stride_patch" >&2
    exit 2
}
[ -f "$usc_guard_patch" ] || {
    echo "missing $usc_guard_patch" >&2
    exit 2
}
[ -f "$cpu_publish_patch" ] || {
    echo "missing $cpu_publish_patch" >&2
    exit 2
}
[ -f "$read_set_patch" ] || {
    echo "missing $read_set_patch" >&2
    exit 2
}
[ -f "$native_staging_patch" ] || {
    echo "missing $native_staging_patch" >&2
    exit 2
}
[ -f "$absolute_usc_patch" ] || {
    echo "missing $absolute_usc_patch" >&2
    exit 2
}
[ -f "$wait_alias_patch" ] || {
    echo "missing $wait_alias_patch" >&2
    exit 2
}
[ -f "$va_wait_patch" ] || {
    echo "missing $va_wait_patch" >&2
    exit 2
}
[ -f "$scanout_donor_patch" ] || {
    echo "missing $scanout_donor_patch" >&2
    exit 2
}
[ -f "$shared_semantics_patch" ] || {
    echo "missing $shared_semantics_patch" >&2
    exit 2
}
[ -f "$geometry_heap_patch" ] || {
    echo "missing $geometry_heap_patch" >&2
    exit 2
}
[ -f "$read_set_cache_patch" ] || {
    echo "missing $read_set_cache_patch" >&2
    exit 2
}
[ -f "$empty_submit_sync_patch" ] || {
    echo "missing $empty_submit_sync_patch" >&2
    exit 2
}
[ -f "$signal_only_submit_patch" ] || {
    echo "missing $signal_only_submit_patch" >&2
    exit 2
}
[ -f "$real_submit_output_patch" ] || {
    echo "missing $real_submit_output_patch" >&2
    exit 2
}
[ -f "$real_submit_retire_remove_patch" ] || {
    echo "missing $real_submit_retire_remove_patch" >&2
    exit 2
}
[ -f "$signal_only_binary_patch" ] || {
    echo "missing $signal_only_binary_patch" >&2
    exit 2
}
[ -f "$dynamic_uma_budget_patch" ] || {
    echo "missing $dynamic_uma_budget_patch" >&2
    exit 2
}
[ -f "$bounded_disasm_patch" ] || {
    echo "missing $bounded_disasm_patch" >&2
    exit 2
}
[ -f "$wddm_core/agxw_contract.c" ] || {
    echo "missing AppleAgxWddm contract core at $wddm_core" >&2
    exit 2
}

out=$(mktemp -d "${TMPDIR:-/tmp}/honeykrisp-d3dkmt-tests.XXXXXX")
cleanup() { rm -rf "$out"; }
trap cleanup EXIT HUP INT TERM

# Extract only the new winsys sources. They are pure additions, so `git apply`
# reproduces them into an empty directory with no Mesa tree present. Run with
# the temporary tree as the working directory: `git apply --directory=$out`
# can return success while selecting zero paths because the absolute prefix is
# applied before the --include match (observed on macOS git 2.50), silently
# skipping the entire suite.
mkdir -p "$out/src"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' "$patch"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' "$external_patch"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' "$reservation_patch"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' "$local_allocation_patch"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' "$usc_wx_patch"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' "$usc_guard_patch"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' \
    "$cpu_publish_patch"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' \
    "$read_set_patch"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' \
    "$native_staging_patch"
git -C "$out" apply --include='src/asahi/lib/agx_d3dkmt*' \
    "$absolute_usc_patch"
git -C "$out" apply \
    --include='src/asahi/lib/agx_d3dkmt_core.c' \
    --include='src/asahi/lib/agx_d3dkmt_core.h' \
    --include='src/asahi/lib/agx_d3dkmt_core_tests.c' \
    "$wait_alias_patch"
git -C "$out" apply \
    --include='src/asahi/lib/agx_d3dkmt_core.c' \
    --include='src/asahi/lib/agx_d3dkmt_core.h' \
    --include='src/asahi/lib/agx_d3dkmt_core_tests.c' \
    "$scanout_donor_patch"
git -C "$out" apply \
    --include='src/asahi/lib/agx_d3dkmt_core.c' \
    --include='src/asahi/lib/agx_d3dkmt_core_tests.c' \
    "$shared_semantics_patch"
git -C "$out" apply --include='src/asahi/vulkan/hk_aurora_scanout.h' \
    "$scanout_stride_patch"
src=$out/src/asahi/lib
scanout_src=$out/src/asahi/vulkan
[ -f "$src/agx_d3dkmt_core.c" ] || {
    echo "failed to extract the winsys sources from $patch" >&2
    exit 3
}

# Successful logical- and physical-device destruction both converge on
# agx_close_device.  The D3DKMT backend must close its winsys there instead of
# treating the winsys pointer as an NT HANDLE and relying on process cleanup.
grep -Fq 'dev->ops.simple_ioctl == agx_device_d3dkmt_ops.simple_ioctl' \
    "$close_patch"
grep -Fq 'agx_d3dkmt_close_device(dev);' "$close_patch"
grep -Fq '0046-close-D3DKMT-winsys-on-device-teardown.patch' \
    "$port/build-windows.sh"

# Render targets are known precisely at command-record time. Keep their
# firmware attachment hints adjacent to the VDM command, including through
# the default one-hardware-command submit splitter.
grep -Fq 'hk_cs_init_fragment_attachments(cs, render);' "$attachment_patch"
grep -Fq '.cmd_type = DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS' "$attachment_patch"
grep -Fq 'while (hardware_count < count)' "$attachment_patch"
grep -Fq 'first_hardware->vdm_barrier' "$attachment_patch"
grep -Fq '0047-hk-fragment-attachment-hints.patch' \
    "$port/build-windows.sh"

# Fixed-function ISP query results and firmware timestamps are writes just as
# render targets are. Honeykrisp owns their exact ranges, so it must add them
# to the command-local set instead of making the KMD infer a size from a DVA.
grep -Fq 'cmd->state.gfx.occlusion.mode != AGX_VISIBILITY_MODE_NONE' \
    "$write_set_patch"
grep -Fq '.pointer = dev->occlusion_queries.bo->va->addr' \
    "$write_set_patch"
grep -Fq '.size = dev->occlusion_queries.bo->size' "$write_set_patch"
grep -Fq '.pointer = cs->timestamp.end.addr' "$write_set_patch"
grep -Fq '.size = sizeof(uint64_t)' "$write_set_patch"
grep -Fq '.cmd_type = DRM_ASAHI_SET_COMPUTE_ATTACHMENTS' \
    "$write_set_patch"
grep -Fq 'Never silently omit a GPU output' "$write_set_patch"
grep -Fq '0057-publish-nonshader-write-sets.patch' \
    "$port/build-windows.sh"

# The explicit compiler diagnostic must cover internal IMG2BUF shaders; the
# default compilation path is unchanged when AGX_MESA_DEBUG is absent.
grep -Fq 'preamble_size && !(agx_compiler_debug & AGX_DBG_NOPREAMBLE)' \
    "$nopreamble_patch"
grep -Fq '0048-honor-nopreamble-for-internal-shaders.patch' \
    "$port/build-windows.sh"
grep -Fq 'AGX_DBG_RESOURCE' "$attachment_log_patch"
grep -Fq 'HK_FRAGMENT_ATTACHMENTS count=%u' "$attachment_log_patch"
grep -Fq '0049-log-fragment-attachment-debug.patch' \
    "$port/build-windows.sh"
grep -Fq 'if (record->borrowed)' "$local_allocation_patch"
grep -Fq 'agx_d3dkmt_bo_import_local' "$local_allocation_patch"
grep -Fq 'AGX_D3DKMT_LOCAL_ALLOCATION_TAG' "$local_allocation_patch"
grep -Fq '0050-import-borrowed-local-D3DKMT-allocation.patch' \
    "$port/build-windows.sh"

# A backend-specific NIR intrinsic is an optimization contract, not a license
# to terminate a system process.  Shifts 0..4 retain the immediate encoding;
# nonconstant and out-of-domain constants must converge on the general BFI
# lowering before the packer's always-live assertion.
grep -Fq 'if (!constant_shift || shift > 4)' "$imadshl_patch"
grep -Fq 's2 = agx_bfi(b, agx_immediate(0), s2, s3, 0);' \
    "$imadshl_patch"
grep -Fq 'shift = 0;' "$imadshl_patch"
grep -Fq 'assert(shift <= 4 && "domain restriction on the input NIR");' \
    "$imadshl_patch"
grep -Fq '0051-lower-out-of-domain-imadshl.patch' \
    "$port/build-windows.sh"

# Native ST_VARY accepts only a 32-bit value.  Preserve already-32-bit output
# values and use the logical store_output source type to upconvert every
# 16-bit mediump producer before the backend-specific intrinsic is created.
grep -Fq 'if (value->bit_size == 32)' "$uvs_patch"
grep -Fq 'assert(value->bit_size == 16);' "$uvs_patch"
grep -Fq 'nir_alu_type_get_base_type(nir_intrinsic_src_type(intr))' \
    "$uvs_patch"
grep -Fq 'nir_convert_to_bit_size(b, value, type, 32)' "$uvs_patch"
grep -Fq 'value = upconvert_uvs_value(b, intr, value);' "$uvs_patch"
grep -Fq '0052-upconvert-16bit-uvs-outputs.patch' \
    "$port/build-windows.sh"

# agx_bo_create can fail before util_vma_heap_init.  The pre-init path owns no
# BO or descriptor set and must not enter the generic destructor, whose first
# action is util_vma_heap_finish on an initialized heap.
grep -Fq 'vk_object_free(&dev->vk, pAllocator, pool);' \
    "$descriptor_pool_patch"
if grep -Eq '^\+[[:space:]]*hk_destroy_descriptor_pool\(' \
    "$descriptor_pool_patch"; then
    echo "descriptor-pool allocation failure still calls generic destroy" >&2
    exit 3
fi
grep -Fq '0053-fix-descriptor-pool-preinit-cleanup.patch' \
    "$port/build-windows.sh"

# DWM has substantially less than 64 KiB of stack available when DXVK asks
# Honeykrisp to compile its first desktop shader.  The backend's register-wide
# parallel-copy scratch context must therefore be heap-owned and freed at the
# same function boundary; the old automatic _ctx deterministically faults in
# ARM64 __chkstk.
grep -Fq 'struct copy_ctx *ctx = calloc(1, sizeof(*ctx));' \
    "$parallel_copy_patch"
grep -Fq 'UNREACHABLE("failed to allocate parallel-copy context");' \
    "$parallel_copy_patch"
grep -Fq 'free(ctx);' "$parallel_copy_patch"
if grep -Eq '^\+[[:space:]]*struct copy_ctx _ctx' "$parallel_copy_patch"; then
    echo "parallel-copy context remains stack allocated" >&2
    exit 3
fi
grep -Fq '0054-heap-agx-parallel-copy-context.patch' \
    "$port/build-windows.sh"

# Windows materializes a writable executable request as NoExecute.  The USC
# VA policy is already the source of executability, so it must also remove GPU
# write access before D3DKMTUpdateGpuVirtualAddress reaches VidMm.
grep -Fq 'prot &= ~AGX_KMT_GPUVA_PROT_WRITE;' "$usc_wx_patch"
grep -Fq 'drv &= ~(uint64_t)AGXW_VAPROT_WRITE_ONLY;' "$usc_wx_patch"
grep -Fq '0055-map-USC-read-execute-on-D3DKMT.patch' \
    "$port/build-windows.sh"

# The D3DKMT LUID is the one identity Vulkan and DXGI can legally share.
grep -Fq 'memcpy(properties.deviceLUID, &pdev->adapter_luid, VK_LUID_SIZE);' \
    "$luid_patch"
grep -Fq 'properties.deviceNodeMask = 1;' "$luid_patch"
grep -Fq 'properties.deviceLUIDValid = true;' "$luid_patch"
grep -Fq '0056-publish-D3DKMT-adapter-LUID.patch' \
    "$port/build-windows.sh"

# General shader outputs are exact only when shader analysis, descriptor
# sidecars and per-pipe queue publication all agree. Unsupported raw/global,
# dynamic-offset and update-after-bind writes must clear the completeness bit
# rather than silently claiming fence coherency on fragmented mappings.
grep -Fq 'struct hk_cs_write_tracker' "$shader_write_set_patch"
grep -Fq 'write_range_index' "$shader_write_set_patch"
grep -Fq 'hk_analyze_external_writes' "$shader_write_set_patch"
grep -Fq 'HK_CS_WRITE_VERTEX' "$shader_write_set_patch"
grep -Fq 'HK_CS_WRITE_COMPUTE' "$shader_write_set_patch"
grep -Fq 'DRM_ASAHI_SET_VERTEX_ATTACHMENTS' "$shader_write_set_patch"
grep -Fq 'DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS' "$shader_write_set_patch"
grep -Fq 'DRM_ASAHI_SET_COMPUTE_ATTACHMENTS' "$shader_write_set_patch"
grep -Fq 'VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC' \
    "$shader_write_set_patch"
grep -Fq 'VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT' \
    "$shader_write_set_patch"
grep -Fq 'tracker->incomplete = true;' "$shader_write_set_patch"
grep -Fq 'AGX_SUBMIT_WRITE_SET_COMPLETE' "$shader_write_set_patch"
grep -Fq 'AGXW_SUBMIT_WRITE_SET_COMPLETE' "$shader_write_set_patch"
grep -Fq '0058-publish-general-shader-write-sets.patch' \
    "$port/build-windows.sh"

# Only Aurora's private linear primary may override AIL's normal 128-byte row
# alignment. The pNext record must be consumed before generic vk_image_init,
# and the measured Vulkan layout must flow from this exact per-image stride.
grep -Fq 'HK_AURORA_TIGHT_LINEAR_IMAGE_STYPE' "$scanout_stride_patch"
grep -Fq 'common_info.pNext = aurora->pNext;' "$scanout_stride_patch"
grep -Fq 'pCreateInfo = &common_info;' "$scanout_stride_patch"
grep -Fq 'uint32_t linear_stride_B = aurora_stride_B;' \
    "$scanout_stride_patch"
grep -Fq 'requested_stride_B != tight_stride_B' "$scanout_stride_patch"
grep -Fq '(requested_stride_B & 15u) != 0' "$scanout_stride_patch"
grep -Fq '0059-honor-exact-Aurora-scanout-stride.patch' \
    "$port/build-windows.sh"

# A mutable policy value must never classify the fixed 4 GiB zero page as
# executable.  Rebuild the bind-time window from shader_base, compare the
# winsys copy, and validate the final operation array at the syscall boundary.
# The impossible path must fail before dxgkrnl and leave one persistent record.
grep -Fq 'shader_base < AGX_D3DKMT_USC_MIN_BASE' "$usc_guard_patch"
grep -Fq 'runtime->usc_base != shader_base' "$usc_guard_patch"
grep -Fq 'agx_d3dkmt_validate_translated_binds' "$usc_guard_patch"
grep -Fq 'd3dkmt_gpuva_guard_report("pre-submit"' "$usc_guard_patch"
grep -Fq 'honeykrisp-gpuva-guard.log' "$usc_guard_patch"
grep -Fq '0060-guard-D3DKMT-USC-policy.patch' "$port/build-windows.sh"

# A persistent Lock2 mapping is not a cache handoff. Executable allocations
# must be cacheable, and every CPU upload plus the submit staging copy must be
# published through the exact WDDM 2.0 cache-invalidation thunk before GPU use.
grep -Fq 'agx_d3dkmt_cpu_visible_flags' "$cpu_publish_patch"
grep -Fq 'D3DKMTInvalidateCache' "$cpu_publish_patch"
grep -Fq 'agx_bo_sync_for_device(*out_bo' "$cpu_publish_patch"
grep -Fq 'agx_bo_sync_for_device(shader->bo, 0, size)' "$cpu_publish_patch"
grep -Fq 'agx_bo_sync_for_device(linked->bo, 0, size)' "$cpu_publish_patch"
grep -Fq 'staging, 0,' "$cpu_publish_patch"
grep -Fq '0061-publish-CPU-written-executables.patch' \
    "$port/build-windows.sh"

# Dynamic BG/EOT shaders carry a compiler-declared main entry just like the
# Gallium and precompiled-program paths.  Executing the allocation base can
# select an all-zero aligned prefix instead of main code.
grep -Fq 'shader->ptr + shader->info.main_offset' "$bg_eot_entry_patch"
grep -Fq '0062-use-main-offset-for-BG-EOT-shaders.patch' \
    "$port/build-windows.sh"
grep -Fq 'NTAGX_BG_EOT_LOG' "$bg_eot_log_patch"
grep -Fq 'source_main=%zu/%08x mapped_main=%zu/%08x' "$bg_eot_log_patch"
grep -Fq '0063-log-BG-EOT-upload-identity.patch' "$port/build-windows.sh"

# Version 3 publishes the DMA header itself plus the complete set of live
# CPU-writable BO ranges. The core helper keeps the vector canonical and
# bounded, and overflow fails before the first D3DKMT operation.
grep -Fq 'd3dkmt_build_read_set' "$read_set_patch"
grep -Fq 'bo->_map == NULL' "$read_set_patch"
grep -Fq 'AGXW_SUBMIT_READ_SET_COMPLETE' "$read_set_patch"
grep -Fq 'test_read_range_canonicalization' "$read_set_patch"
grep -Fq '0064-publish-complete-CPU-read-set.patch' "$port/build-windows.sh"

# The full host-coherent safety declaration must still be copied into every
# submit, but unchanged membership must not rescan max_handle or allocate a
# fresh private blob on the hot path. Creation/mapping/retirement and all
# external-import paths invalidate the cache, whose storage is context-owned
# until queue teardown.
python3 "$here/test_submit_readset_cache_contract.py" \
    --patch "$read_set_cache_patch" \
    --build "$port/build-windows.sh"
python3 "$here/test_empty_submit_sync_contract.py"
python3 "$here/test_signal_only_empty_submit_contract.py"
python3 "$here/test_sync_gap_trace_contract.py"
python3 "$here/test_real_submit_output_fence_contract.py"
python3 "$here/test_signal_only_binary_contract.py"
python3 "$here/test_dynamic_uma_budget_contract.py"

# The byte-exact DMA payload is normally smaller than one native page and is
# deliberately rejected by the shared range validator. The submit declaration
# must therefore use the staging allocation's aligned size.
grep -Fq '+          staging_va, staging->size' "$native_staging_patch"
grep -Fq -- '-          staging_va, dma_bytes' "$native_staging_patch"
grep -Fq '0x1500000000ull, 0x100' "$native_staging_patch"
grep -Fq 'AGX_D3DKMT_ERR_INVAL' "$native_staging_patch"
grep -Fq '0066-publish-native-staging-read-range.patch' \
    "$port/build-windows.sh"

# agx_va::addr is already absolute even for the USC heap. Re-biasing a
# low-VA BO by shader_base publishes an unmapped address and makes KMD reject
# the submit at its declared-read-set UAT walk.
grep -Fq -- '-         gpu_va += dev->shader_base;' "$absolute_usc_patch"
grep -Fq -- '-      staging_va += dev->shader_base;' "$absolute_usc_patch"
if grep -Eq '^\+[[:space:]]*(gpu_va|staging_va) \+= dev->shader_base;' \
    "$absolute_usc_patch"; then
    echo "absolute USC read-set address is still double-biased" >&2
    exit 3
fi
grep -Fq '0067-keep-absolute-USC-read-addresses.patch' \
    "$port/build-windows.sh"

# D3DKMT exposes no documented cancellation for an async CPU wait. Never
# leave an event armed past a timeout or alias concurrent callers onto one
# manual-reset event: finite waits use the CPU-visible fence mapping and
# infinite waits use the synchronous NULL-event form. The core suite below
# stress-tests the stateless wait predicate from eight concurrent threads.
grep -Fq 'agx_d3dkmt_cpu_wait_probe' "$wait_alias_patch"
grep -Fq '.hAsyncEvent = NULL' "$wait_alias_patch"
grep -Fq 'test_cpu_wait_probe_is_reentrant' "$wait_alias_patch"
if grep -Eq '^\+[[:space:]]*(ResetEvent|WaitForSingleObject|CreateEventW)' \
    "$wait_alias_patch"; then
    echo "D3DKMT wait patch still arms a caller-owned async event" >&2
    exit 3
fi
grep -Fq '0068-fix-D3DKMT-CPU-wait-aliasing.patch' \
    "$port/build-windows.sh"

# GPUVA completion is a correctness interlock, not a deadline. A live DWM
# capture proved Sleep(1) can remain asleep after the monitored value reaches
# its target, so this exact call must select 0068's synchronous NULL-event
# D3DKMT path and the production build must apply it last.
grep -Fq 'completion_value, AGX_D3DKMT_INFINITE);' "$va_wait_patch"
if grep -Eq '^\+[[:space:]]*.*(Sleep|SwitchToThread|10000u)' \
    "$va_wait_patch"; then
    echo "GPUVA completion patch still introduces polling or a deadline" >&2
    exit 3
fi
grep -Fq '0080-use-synchronous-VA-fence-wait.patch' \
    "$port/build-windows.sh"

# A failed lazy heap allocation must remain retryable and propagate through
# command-buffer state. This contract also exercises exact-fit heap arithmetic
# so the GPU-side allocator does not reject its last valid byte range.
python3 "$here/test_hk_geometry_heap_contract.py"

# SHARED is Mesa's no-local-cache lifetime bit; only SHAREABLE means the BO
# needs an OS resource/share handle. Explicit Win32 external allocations set
# both, while SHARED-only query/timestamp storage stays VM-private.
grep -Fq 'agx_bo_flags & AGX_D3DKMT_BO_SHAREABLE' \
    "$shared_semantics_patch"
grep -Fq '0073-distinguish-shared-from-shareable-BOs.patch' \
    "$port/build-windows.sh"

# The generated decoder looks ahead by sixteen bytes, while callers supply an
# exact shader length.  Every entry point must carry that remaining length;
# the private decoder pads only its own local buffer and rejects a declared
# instruction that crosses the real end.  This is the exact LogonUI
# vulkan_asahi+0x38703c access-violation seam.
grep -Fq 'size_t available, bool verbose' "$bounded_disasm_patch"
grep -Fq 'BITSET_WORD tmp[4] = {0};' "$bounded_disasm_patch"
grep -Fq 'MIN2(available, sizeof(tmp))' "$bounded_disasm_patch"
grep -Fq 'if (n > available)' "$bounded_disasm_patch"
grep -Fq 'if (available < 2)' "$bounded_disasm_patch"
grep -Fq 'if (length == 0 || length > available)' "$bounded_disasm_patch"
grep -Fq '0065-bound-AGX-disassembler-input.patch' "$port/build-windows.sh"

# Windows can demote one leaf-table span from 64 KiB to 4 KiB PTEs.  The
# fixed zero/scratch table must therefore be disjoint from both render heaps,
# or a harmless bookkeeping mapping can silently disable the native fast path.
grep -Fq 'const uint64_t uat_leaf_span = UINT64_C(0x02000000);' \
    "$reservation_patch" "$port/patches/0043-use-64K-D3DKMT-allocation-pages.patch"
grep -Fq '(AGX_ZERO_PAGE_ADDRESS / uat_leaf_span) ==' \
    "$port/patches/0043-use-64K-D3DKMT-allocation-pages.patch"
grep -Fq '(dev->shader_base / uat_leaf_span) ==' \
    "$port/patches/0043-use-64K-D3DKMT-allocation-pages.patch"

compiler=${CC:-cc}
sanitizer=${SANITIZER_CC:-clang}

build_and_run() {
    name=$1
    shift
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Werror -pthread \
        -I"$src" -I"$wddm_core" "$@" -o "$out/$name"
    "$out/$name"
}

build_and_run_sanitized() {
    name=$1
    shift
    "$sanitizer" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -pthread \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I"$src" -I"$wddm_core" "$@" -o "$out/$name-san"
    "$out/$name-san"
}

suites() {
    runner=$1

    "$runner" d3dkmt-core \
        "$src/agx_d3dkmt_core.c" \
        "$wddm_core/agxw_contract.c" \
        "$src/agx_d3dkmt_core_tests.c"
    "$runner" aurora-scanout-stride \
        -I"$scanout_src" \
        "$here/HkAuroraScanoutTests.c"
}

suites build_and_run

if command -v "$sanitizer" >/dev/null 2>&1; then
    echo "honeykrisp-d3dkmt: re-running under ASan/UBSan"
    suites build_and_run_sanitized
else
    echo "honeykrisp-d3dkmt: clang not found; skipping sanitizer pass"
fi

# ---------------------------------------------------------------------------
# D3DKMT ABI conformance against the real Windows SDK headers.
#
# The three headers are copied into an isolated directory on purpose: the SDK
# also ships its own windows.h/windef.h/minwindef.h, and putting the whole SDK
# include tree on the path would shadow llvm-mingw's and fail to build. In
# isolation, d3dkmthk.h + d3dkmdt.h + d3dukmdt.h compile cleanly against
# mingw's windows.h, which is what makes this check possible on a host with no
# Windows at all.
# ---------------------------------------------------------------------------
toolchains=${TOOLCHAINS:-$HOME/toolchains}
sdk_default=$HOME/Developer/Asahi/windows-on-apple-silicon/build/deps/windows-sdk-cpp-26100.6584/package/c/Include/10.0.26100.0/shared
sdk=${WINDOWS_SDK_SHARED:-$sdk_default}

conformance_ran=0
for triple in aarch64-w64-mingw32 x86_64-w64-mingw32; do
    cxx=$toolchains/llvm-mingw/bin/$triple-clang++
    if [ ! -x "$cxx" ] || [ ! -f "$sdk/d3dkmthk.h" ]; then
        continue
    fi

    iso=$out/sdk-isolated
    mkdir -p "$iso"
    cp "$sdk/d3dkmthk.h" "$sdk/d3dkmdt.h" "$sdk/d3dukmdt.h" "$iso/"

    echo "==> D3DKMT ABI conformance ($triple)"
    "$cxx" -fsyntax-only -std=c++17 -w \
        -I"$iso" -I"$src" -I"$wddm_core" \
        "$src/agx_d3dkmt_conformance.cpp"
    conformance_ran=1
done

if [ "$conformance_ran" = 0 ]; then
    echo "==> SKIPPED: D3DKMT ABI conformance"
    echo "    needs llvm-mingw (TOOLCHAINS=$toolchains) and a Windows SDK"
    echo "    (WINDOWS_SDK_SHARED=$sdk)"
    echo "    The vendored D3DKMT layout in agx_d3dkmt.h is UNVERIFIED in this run."
fi

echo "honeykrisp-d3dkmt host tests: OK"
