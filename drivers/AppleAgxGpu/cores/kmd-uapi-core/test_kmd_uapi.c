/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "kmd_uapi.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("kmd-uapi: FAIL: %s\n", what);
        exit(1);
    }
}

/* -------------------------------------------------------------------------
 * Runtime offsetof/sizeof checks for every struct. The header already pins
 * these via _Static_assert (so a mismatch fails the build outright); this
 * duplicates them as runtime checks per the task's test requirements, and
 * gives readable failure messages if a future edit desyncs the two.
 * ------------------------------------------------------------------------- */
static void test_sizes_offsets(void)
{
    check(sizeof(struct ntasi_kmd_uapi_params_global) == 592, "sizeof params_global");
    check(offsetof(struct ntasi_kmd_uapi_params_global, features) == 0, "params_global.features");
    check(offsetof(struct ntasi_kmd_uapi_params_global, gpu_generation) == 8, "params_global.gpu_generation");
    check(offsetof(struct ntasi_kmd_uapi_params_global, gpu_variant) == 12, "params_global.gpu_variant");
    check(offsetof(struct ntasi_kmd_uapi_params_global, gpu_revision) == 16, "params_global.gpu_revision");
    check(offsetof(struct ntasi_kmd_uapi_params_global, chip_id) == 20, "params_global.chip_id");
    check(offsetof(struct ntasi_kmd_uapi_params_global, num_dies) == 24, "params_global.num_dies");
    check(offsetof(struct ntasi_kmd_uapi_params_global, num_clusters_total) == 28, "params_global.num_clusters_total");
    check(offsetof(struct ntasi_kmd_uapi_params_global, num_cores_per_cluster) == 32, "params_global.num_cores_per_cluster");
    check(offsetof(struct ntasi_kmd_uapi_params_global, max_frequency_khz) == 36, "params_global.max_frequency_khz");
    check(offsetof(struct ntasi_kmd_uapi_params_global, core_masks) == 40, "params_global.core_masks");
    check(offsetof(struct ntasi_kmd_uapi_params_global, vm_start) == 552, "params_global.vm_start");
    check(offsetof(struct ntasi_kmd_uapi_params_global, vm_end) == 560, "params_global.vm_end");
    check(offsetof(struct ntasi_kmd_uapi_params_global, vm_kernel_min_size) == 568, "params_global.vm_kernel_min_size");
    check(offsetof(struct ntasi_kmd_uapi_params_global, max_commands_per_submission) == 576, "params_global.max_commands_per_submission");
    check(offsetof(struct ntasi_kmd_uapi_params_global, max_attachments) == 580, "params_global.max_attachments");
    check(offsetof(struct ntasi_kmd_uapi_params_global, command_timestamp_frequency_hz) == 584, "params_global.command_timestamp_frequency_hz");

    check(sizeof(struct ntasi_kmd_uapi_get_params) == 24, "sizeof get_params");
    check(offsetof(struct ntasi_kmd_uapi_get_params, param_group) == 0, "get_params.param_group");
    check(offsetof(struct ntasi_kmd_uapi_get_params, pad) == 4, "get_params.pad");
    check(offsetof(struct ntasi_kmd_uapi_get_params, pointer) == 8, "get_params.pointer");
    check(offsetof(struct ntasi_kmd_uapi_get_params, size) == 16, "get_params.size");

    check(sizeof(struct ntasi_kmd_uapi_vm_create) == 24, "sizeof vm_create");
    check(offsetof(struct ntasi_kmd_uapi_vm_create, kernel_start) == 0, "vm_create.kernel_start");
    check(offsetof(struct ntasi_kmd_uapi_vm_create, kernel_end) == 8, "vm_create.kernel_end");
    check(offsetof(struct ntasi_kmd_uapi_vm_create, vm_id) == 16, "vm_create.vm_id");
    check(offsetof(struct ntasi_kmd_uapi_vm_create, pad) == 20, "vm_create.pad");

    check(sizeof(struct ntasi_kmd_uapi_vm_destroy) == 8, "sizeof vm_destroy");
    check(offsetof(struct ntasi_kmd_uapi_vm_destroy, vm_id) == 0, "vm_destroy.vm_id");
    check(offsetof(struct ntasi_kmd_uapi_vm_destroy, pad) == 4, "vm_destroy.pad");

    check(sizeof(struct ntasi_kmd_uapi_gem_create) == 24, "sizeof gem_create");
    check(offsetof(struct ntasi_kmd_uapi_gem_create, size) == 0, "gem_create.size");
    check(offsetof(struct ntasi_kmd_uapi_gem_create, flags) == 8, "gem_create.flags");
    check(offsetof(struct ntasi_kmd_uapi_gem_create, vm_id) == 12, "gem_create.vm_id");
    check(offsetof(struct ntasi_kmd_uapi_gem_create, handle) == 16, "gem_create.handle");
    check(offsetof(struct ntasi_kmd_uapi_gem_create, pad) == 20, "gem_create.pad");

    check(sizeof(struct ntasi_kmd_uapi_gem_mmap_offset) == 16, "sizeof gem_mmap_offset");
    check(offsetof(struct ntasi_kmd_uapi_gem_mmap_offset, handle) == 0, "gem_mmap_offset.handle");
    check(offsetof(struct ntasi_kmd_uapi_gem_mmap_offset, flags) == 4, "gem_mmap_offset.flags");
    check(offsetof(struct ntasi_kmd_uapi_gem_mmap_offset, offset) == 8, "gem_mmap_offset.offset");

    check(sizeof(struct ntasi_kmd_uapi_gem_bind_op) == 32, "sizeof gem_bind_op");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_op, flags) == 0, "gem_bind_op.flags");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_op, handle) == 4, "gem_bind_op.handle");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_op, offset) == 8, "gem_bind_op.offset");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_op, range) == 16, "gem_bind_op.range");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_op, addr) == 24, "gem_bind_op.addr");

    check(sizeof(struct ntasi_kmd_uapi_vm_bind) == 24, "sizeof vm_bind");
    check(offsetof(struct ntasi_kmd_uapi_vm_bind, vm_id) == 0, "vm_bind.vm_id");
    check(offsetof(struct ntasi_kmd_uapi_vm_bind, num_binds) == 4, "vm_bind.num_binds");
    check(offsetof(struct ntasi_kmd_uapi_vm_bind, stride) == 8, "vm_bind.stride");
    check(offsetof(struct ntasi_kmd_uapi_vm_bind, pad) == 12, "vm_bind.pad");
    check(offsetof(struct ntasi_kmd_uapi_vm_bind, userptr) == 16, "vm_bind.userptr");

    check(sizeof(struct ntasi_kmd_uapi_gem_bind_object) == 40, "sizeof gem_bind_object");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_object, op) == 0, "gem_bind_object.op");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_object, flags) == 4, "gem_bind_object.flags");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_object, handle) == 8, "gem_bind_object.handle");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_object, vm_id) == 12, "gem_bind_object.vm_id");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_object, offset) == 16, "gem_bind_object.offset");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_object, range) == 24, "gem_bind_object.range");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_object, object_handle) == 32, "gem_bind_object.object_handle");
    check(offsetof(struct ntasi_kmd_uapi_gem_bind_object, pad) == 36, "gem_bind_object.pad");

    check(sizeof(struct ntasi_kmd_uapi_queue_create) == 24, "sizeof queue_create");
    check(offsetof(struct ntasi_kmd_uapi_queue_create, flags) == 0, "queue_create.flags");
    check(offsetof(struct ntasi_kmd_uapi_queue_create, vm_id) == 4, "queue_create.vm_id");
    check(offsetof(struct ntasi_kmd_uapi_queue_create, priority) == 8, "queue_create.priority");
    check(offsetof(struct ntasi_kmd_uapi_queue_create, queue_id) == 12, "queue_create.queue_id");
    check(offsetof(struct ntasi_kmd_uapi_queue_create, usc_exec_base) == 16, "queue_create.usc_exec_base");

    check(sizeof(struct ntasi_kmd_uapi_queue_destroy) == 8, "sizeof queue_destroy");
    check(offsetof(struct ntasi_kmd_uapi_queue_destroy, queue_id) == 0, "queue_destroy.queue_id");
    check(offsetof(struct ntasi_kmd_uapi_queue_destroy, pad) == 4, "queue_destroy.pad");

    check(sizeof(struct ntasi_kmd_uapi_sync) == 16, "sizeof sync");
    check(offsetof(struct ntasi_kmd_uapi_sync, sync_type) == 0, "sync.sync_type");
    check(offsetof(struct ntasi_kmd_uapi_sync, handle) == 4, "sync.handle");
    check(offsetof(struct ntasi_kmd_uapi_sync, timeline_value) == 8, "sync.timeline_value");

    check(sizeof(struct ntasi_kmd_uapi_cmd_header) == 8, "sizeof cmd_header");
    check(offsetof(struct ntasi_kmd_uapi_cmd_header, cmd_type) == 0, "cmd_header.cmd_type");
    check(offsetof(struct ntasi_kmd_uapi_cmd_header, size) == 2, "cmd_header.size");
    check(offsetof(struct ntasi_kmd_uapi_cmd_header, vdm_barrier) == 4, "cmd_header.vdm_barrier");
    check(offsetof(struct ntasi_kmd_uapi_cmd_header, cdm_barrier) == 6, "cmd_header.cdm_barrier");

    check(sizeof(struct ntasi_kmd_uapi_submit) == 40, "sizeof submit");
    check(offsetof(struct ntasi_kmd_uapi_submit, syncs) == 0, "submit.syncs");
    check(offsetof(struct ntasi_kmd_uapi_submit, cmdbuf) == 8, "submit.cmdbuf");
    check(offsetof(struct ntasi_kmd_uapi_submit, flags) == 16, "submit.flags");
    check(offsetof(struct ntasi_kmd_uapi_submit, queue_id) == 20, "submit.queue_id");
    check(offsetof(struct ntasi_kmd_uapi_submit, in_sync_count) == 24, "submit.in_sync_count");
    check(offsetof(struct ntasi_kmd_uapi_submit, out_sync_count) == 28, "submit.out_sync_count");
    check(offsetof(struct ntasi_kmd_uapi_submit, cmdbuf_size) == 32, "submit.cmdbuf_size");
    check(offsetof(struct ntasi_kmd_uapi_submit, pad) == 36, "submit.pad");

    check(sizeof(struct ntasi_kmd_uapi_get_time) == 16, "sizeof get_time");
    check(offsetof(struct ntasi_kmd_uapi_get_time, flags) == 0, "get_time.flags");
    check(offsetof(struct ntasi_kmd_uapi_get_time, gpu_timestamp) == 8, "get_time.gpu_timestamp");

    /* --- PART 2: syncobj + GEM-lifecycle wire structs (ids 11-22). --- */
    check(sizeof(struct ntasi_kmd_uapi_syncobj_create) == 8, "sizeof syncobj_create");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_create, handle) == 0, "syncobj_create.handle");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_create, flags) == 4, "syncobj_create.flags");

    check(sizeof(struct ntasi_kmd_uapi_syncobj_destroy) == 8, "sizeof syncobj_destroy");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_destroy, handle) == 0, "syncobj_destroy.handle");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_destroy, pad) == 4, "syncobj_destroy.pad");

    check(sizeof(struct ntasi_kmd_uapi_syncobj_array) == 16, "sizeof syncobj_array");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_array, handles) == 0, "syncobj_array.handles");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_array, count_handles) == 8, "syncobj_array.count_handles");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_array, pad) == 12, "syncobj_array.pad");

    check(sizeof(struct ntasi_kmd_uapi_syncobj_wait) == 40, "sizeof syncobj_wait");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_wait, handles) == 0, "syncobj_wait.handles");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_wait, timeout_nsec) == 8, "syncobj_wait.timeout_nsec");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_wait, count_handles) == 16, "syncobj_wait.count_handles");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_wait, flags) == 20, "syncobj_wait.flags");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_wait, first_signaled) == 24, "syncobj_wait.first_signaled");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_wait, pad) == 28, "syncobj_wait.pad");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_wait, deadline_nsec) == 32, "syncobj_wait.deadline_nsec");

    check(sizeof(struct ntasi_kmd_uapi_syncobj_timeline_wait) == 48, "sizeof syncobj_timeline_wait");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, handles) == 0, "syncobj_timeline_wait.handles");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, points) == 8, "syncobj_timeline_wait.points");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, timeout_nsec) == 16, "syncobj_timeline_wait.timeout_nsec");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, count_handles) == 24, "syncobj_timeline_wait.count_handles");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, flags) == 28, "syncobj_timeline_wait.flags");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, first_signaled) == 32, "syncobj_timeline_wait.first_signaled");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, pad) == 36, "syncobj_timeline_wait.pad");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, deadline_nsec) == 40, "syncobj_timeline_wait.deadline_nsec");

    check(sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array) == 24, "sizeof syncobj_timeline_array");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, handles) == 0, "syncobj_timeline_array.handles");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, points) == 8, "syncobj_timeline_array.points");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, count_handles) == 16, "syncobj_timeline_array.count_handles");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, flags) == 20, "syncobj_timeline_array.flags");

    check(sizeof(struct ntasi_kmd_uapi_syncobj_transfer) == 32, "sizeof syncobj_transfer");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, src_handle) == 0, "syncobj_transfer.src_handle");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, dst_handle) == 4, "syncobj_transfer.dst_handle");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, src_point) == 8, "syncobj_transfer.src_point");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, dst_point) == 16, "syncobj_transfer.dst_point");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, flags) == 24, "syncobj_transfer.flags");
    check(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, pad) == 28, "syncobj_transfer.pad");

    check(sizeof(struct ntasi_kmd_uapi_gem_close) == 8, "sizeof gem_close");
    check(offsetof(struct ntasi_kmd_uapi_gem_close, handle) == 0, "gem_close.handle");
    check(offsetof(struct ntasi_kmd_uapi_gem_close, pad) == 4, "gem_close.pad");

    check(sizeof(struct ntasi_kmd_uapi_gem_mmap) == 24, "sizeof gem_mmap");
    check(offsetof(struct ntasi_kmd_uapi_gem_mmap, handle) == 0, "gem_mmap.handle");
    check(offsetof(struct ntasi_kmd_uapi_gem_mmap, flags) == 4, "gem_mmap.flags");
    check(offsetof(struct ntasi_kmd_uapi_gem_mmap, fixed_va) == 8, "gem_mmap.fixed_va");
    check(offsetof(struct ntasi_kmd_uapi_gem_mmap, user_va) == 16, "gem_mmap.user_va");

    check(sizeof(struct ntasi_kmd_uapi_gem_munmap) == 8, "sizeof gem_munmap");
    check(offsetof(struct ntasi_kmd_uapi_gem_munmap, handle) == 0, "gem_munmap.handle");
    check(offsetof(struct ntasi_kmd_uapi_gem_munmap, pad) == 4, "gem_munmap.pad");
}

/* -------------------------------------------------------------------------
 * enum/flag values vs. literals from asahi_drm.h.
 * ------------------------------------------------------------------------- */
static void test_enum_values(void)
{
    /* drm_asahi_ioctl_id (asahi_drm.h:60-96): 11 entries, 0..10, in order. */
    check(NTASI_KMD_UAPI_GET_PARAMS == 0, "id GET_PARAMS");
    check(NTASI_KMD_UAPI_GET_TIME == 1, "id GET_TIME");
    check(NTASI_KMD_UAPI_VM_CREATE == 2, "id VM_CREATE");
    check(NTASI_KMD_UAPI_VM_DESTROY == 3, "id VM_DESTROY");
    check(NTASI_KMD_UAPI_VM_BIND == 4, "id VM_BIND");
    check(NTASI_KMD_UAPI_GEM_CREATE == 5, "id GEM_CREATE");
    check(NTASI_KMD_UAPI_GEM_MMAP_OFFSET == 6, "id GEM_MMAP_OFFSET");
    check(NTASI_KMD_UAPI_GEM_BIND_OBJECT == 7, "id GEM_BIND_OBJECT");
    check(NTASI_KMD_UAPI_QUEUE_CREATE == 8, "id QUEUE_CREATE");
    check(NTASI_KMD_UAPI_QUEUE_DESTROY == 9, "id QUEUE_DESTROY");
    check(NTASI_KMD_UAPI_SUBMIT == 10, "id SUBMIT");
    check(NTASI_KMD_UAPI_IOCTL_ID_COUNT == 11, "ioctl id count");

    check(NTASI_KMD_UAPI_MAX_CLUSTERS == 64, "MAX_CLUSTERS");

    /* drm_asahi_feature (asahi_drm.h:202-216). */
    check(NTASI_KMD_UAPI_FEATURE_SOFT_FAULTS == 0x1ULL, "FEATURE_SOFT_FAULTS");

    /* drm_asahi_gem_flags (asahi_drm.h:285-298). */
    check(NTASI_KMD_UAPI_GEM_WRITEBACK == 0x1, "GEM_WRITEBACK");
    check(NTASI_KMD_UAPI_GEM_VM_PRIVATE == 0x2, "GEM_VM_PRIVATE");

    /* drm_asahi_bind_flags (asahi_drm.h:340-361). */
    check(NTASI_KMD_UAPI_BIND_UNBIND == 0x1, "BIND_UNBIND");
    check(NTASI_KMD_UAPI_BIND_READ == 0x2, "BIND_READ");
    check(NTASI_KMD_UAPI_BIND_WRITE == 0x4, "BIND_WRITE");
    check(NTASI_KMD_UAPI_BIND_SINGLE_PAGE == 0x8, "BIND_SINGLE_PAGE");

    /* drm_asahi_bind_object_op (asahi_drm.h:431-437). */
    check(NTASI_KMD_UAPI_BIND_OBJECT_OP_BIND == 0, "BIND_OBJECT_OP_BIND");
    check(NTASI_KMD_UAPI_BIND_OBJECT_OP_UNBIND == 1, "BIND_OBJECT_OP_UNBIND");

    /* drm_asahi_bind_object_flags (asahi_drm.h:442-448). */
    check(NTASI_KMD_UAPI_BIND_OBJECT_USAGE_TIMESTAMPS == 0x1, "BIND_OBJECT_USAGE_TIMESTAMPS");

    /* drm_asahi_cmd_type (asahi_drm.h:483-522). */
    check(NTASI_KMD_UAPI_CMD_RENDER == 0, "CMD_RENDER");
    check(NTASI_KMD_UAPI_CMD_COMPUTE == 1, "CMD_COMPUTE");
    check(NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS == 2, "SET_VERTEX_ATTACHMENTS");
    check(NTASI_KMD_UAPI_SET_FRAGMENT_ATTACHMENTS == 3, "SET_FRAGMENT_ATTACHMENTS");
    check(NTASI_KMD_UAPI_SET_COMPUTE_ATTACHMENTS == 4, "SET_COMPUTE_ATTACHMENTS");

    /* drm_asahi_priority (asahi_drm.h:531-551). */
    check(NTASI_KMD_UAPI_PRIORITY_LOW == 0, "PRIORITY_LOW");
    check(NTASI_KMD_UAPI_PRIORITY_MEDIUM == 1, "PRIORITY_MEDIUM");
    check(NTASI_KMD_UAPI_PRIORITY_HIGH == 2, "PRIORITY_HIGH");
    check(NTASI_KMD_UAPI_PRIORITY_REALTIME == 3, "PRIORITY_REALTIME");

    /* drm_asahi_sync_type (asahi_drm.h:602-608). */
    check(NTASI_KMD_UAPI_SYNC_SYNCOBJ == 0, "SYNC_SYNCOBJ");
    check(NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ == 1, "SYNC_TIMELINE_SYNCOBJ");

    /* DRM_ASAHI_BARRIER_NONE (asahi_drm.h:631). */
    check(NTASI_KMD_UAPI_BARRIER_NONE == 0xFFFFu, "BARRIER_NONE");

    /* --- PART 2: syncobj + GEM-lifecycle ext ids/flags. --- */
    check(NTASI_KMD_UAPI_EXT_SYNCOBJ_CREATE == 11, "ext id SYNCOBJ_CREATE");
    check(NTASI_KMD_UAPI_EXT_SYNCOBJ_DESTROY == 12, "ext id SYNCOBJ_DESTROY");
    check(NTASI_KMD_UAPI_EXT_SYNCOBJ_SIGNAL == 13, "ext id SYNCOBJ_SIGNAL");
    check(NTASI_KMD_UAPI_EXT_SYNCOBJ_RESET == 14, "ext id SYNCOBJ_RESET");
    check(NTASI_KMD_UAPI_EXT_SYNCOBJ_TIMELINE_SIGNAL == 15, "ext id SYNCOBJ_TIMELINE_SIGNAL");
    check(NTASI_KMD_UAPI_EXT_SYNCOBJ_TIMELINE_WAIT == 16, "ext id SYNCOBJ_TIMELINE_WAIT");
    check(NTASI_KMD_UAPI_EXT_SYNCOBJ_WAIT == 17, "ext id SYNCOBJ_WAIT");
    check(NTASI_KMD_UAPI_EXT_SYNCOBJ_QUERY == 18, "ext id SYNCOBJ_QUERY");
    check(NTASI_KMD_UAPI_EXT_SYNCOBJ_TRANSFER == 19, "ext id SYNCOBJ_TRANSFER");
    check(NTASI_KMD_UAPI_EXT_GEM_CLOSE == 20, "ext id GEM_CLOSE");
    check(NTASI_KMD_UAPI_EXT_GEM_MMAP == 21, "ext id GEM_MMAP");
    check(NTASI_KMD_UAPI_EXT_GEM_MUNMAP == 22, "ext id GEM_MUNMAP");
    check(NTASI_KMD_UAPI_EXT_IOCTL_ID_COUNT == 12, "ext ioctl id count");
    check(NTASI_KMD_UAPI_EXT_IOCTL_ID_FIRST == 11, "ext ioctl id first");
    /* The two id spaces must never overlap or double-count. */
    check(NTASI_KMD_UAPI_IOCTL_ID_COUNT + NTASI_KMD_UAPI_EXT_IOCTL_ID_COUNT == 23,
          "0-10 and 11-22 id spaces together cover exactly 23 ids");

    /* drm_syncobj_create flags (drm.h:896). */
    check(NTASI_KMD_UAPI_SYNCOBJ_CREATE_SIGNALED == 0x1u, "SYNCOBJ_CREATE_SIGNALED");
    /* drm_syncobj_wait flags (drm.h:924-927). */
    check(NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_ALL == 0x1u, "SYNCOBJ_WAIT_FLAGS_WAIT_ALL");
    check(NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT == 0x2u, "SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT");
    check(NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE == 0x4u, "SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE");
    check(NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE == 0x8u, "SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE");
    /* drm_syncobj_timeline_array query flags (drm.h:994). */
    check(NTASI_KMD_UAPI_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED == 0x1u, "SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED");
}

/* -------------------------------------------------------------------------
 * ioctl-number encoding: worked cases. Each literal is hand-computed from
 * DRM_IOCTL_BASE='d'=0x64, DRM_COMMAND_BASE=0x40, and the verified struct
 * sizes above -- i.e. exactly what a real Linux DRM_IOCTL_ASAHI_* would be
 * for this pinned header. Checked three ways: the pure function, the pure
 * macro, and the header's own enum mirror, must all agree.
 * ------------------------------------------------------------------------- */
struct ioctl_case {
    const char *name;
    uint32_t dir;
    uint32_t asahi_id;
    uint32_t struct_size;
    uint32_t expect;
    uint32_t from_enum;
};

static void test_ioctl_encoding(void)
{
    const struct ioctl_case cases[] = {
        { "GET_PARAMS", NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_GET_PARAMS,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_get_params), 0x40186440u, NTASI_KMD_UAPI_IOCTL_GET_PARAMS },
        { "GET_TIME", NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_GET_TIME,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_get_time), 0xC0106441u, NTASI_KMD_UAPI_IOCTL_GET_TIME },
        { "VM_CREATE", NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_VM_CREATE,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_vm_create), 0xC0186442u, NTASI_KMD_UAPI_IOCTL_VM_CREATE },
        { "VM_DESTROY", NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_VM_DESTROY,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_vm_destroy), 0x40086443u, NTASI_KMD_UAPI_IOCTL_VM_DESTROY },
        { "VM_BIND", NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_VM_BIND,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_vm_bind), 0x40186444u, NTASI_KMD_UAPI_IOCTL_VM_BIND },
        { "GEM_CREATE", NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_GEM_CREATE,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_create), 0xC0186445u, NTASI_KMD_UAPI_IOCTL_GEM_CREATE },
        { "GEM_MMAP_OFFSET", NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_GEM_MMAP_OFFSET,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_mmap_offset), 0xC0106446u, NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET },
        { "GEM_BIND_OBJECT", NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_GEM_BIND_OBJECT,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_bind_object), 0xC0286447u, NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT },
        { "QUEUE_CREATE", NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_QUEUE_CREATE,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_queue_create), 0xC0186448u, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE },
        { "QUEUE_DESTROY", NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_QUEUE_DESTROY,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_queue_destroy), 0x40086449u, NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY },
        { "SUBMIT", NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_SUBMIT,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_submit), 0x4028644au, NTASI_KMD_UAPI_IOCTL_SUBMIT },
    };
    size_t i;

    check(sizeof(cases) / sizeof(cases[0]) == NTASI_KMD_UAPI_IOCTL_ID_COUNT, "case table covers all 11 ioctls");

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct ioctl_case *c = &cases[i];
        uint32_t via_asahi_fn = ntasi_kmd_uapi_asahi_ioctl(c->dir, c->asahi_id, c->struct_size);
        uint32_t via_generic_fn = ntasi_kmd_uapi_ioc(c->dir, NTASI_KMD_UAPI_DRM_IOCTL_BASE,
                                                       NTASI_KMD_UAPI_DRM_COMMAND_BASE + c->asahi_id,
                                                       c->struct_size);

        if (via_asahi_fn != c->expect || via_generic_fn != c->expect || c->from_enum != c->expect) {
            printf("kmd-uapi: FAIL ioctl encoding %s: fn=0x%" PRIX32 " generic_fn=0x%" PRIX32
                   " enum=0x%" PRIX32 " expect=0x%" PRIX32 "\n",
                   c->name, via_asahi_fn, via_generic_fn, c->from_enum, c->expect);
            exit(1);
        }
    }

    /* Sanity on the raw bit-packing itself, independent of DRM/Asahi specifics:
     * dir=READ(2)<<30 | type='d'(0x64)<<8 | nr=0x7F | size=0x3FFF(max 14-bit)<<16
     *   = 0x80000000 | 0x3FFF0000 | 0x6400 | 0x7F = 0xBFFF647F. */
    check(ntasi_kmd_uapi_ioc(NTASI_KMD_UAPI_IOCTL_DIR_NONE, 0, 0, 0) == 0, "encode all-zero");
    check(ntasi_kmd_uapi_ioc(NTASI_KMD_UAPI_IOCTL_DIR_READ, 'd', 0x7F, 0x3FFF) == 0xBFFF647Fu,
          "encode max nr/size fields");
}

/* -------------------------------------------------------------------------
 * PART 2 ioctl-number worked cases (ids 11-22): the 9 syncobj literals are
 * pinned from REAL drm.h nr values (0xBF-0xCD, DRM_IOWR i.e. always
 * READWRITE) + the struct sizes verified in test_sizes_offsets(); GEM_CLOSE
 * from the real drm.h nr=0x09 DRM_IOW; GEM_MMAP/GEM_MUNMAP are OUR DESIGN
 * (DRM_COMMAND_BASE + 11/12, continuing the PART-1 asahi-id numbering).
 * ------------------------------------------------------------------------- */
static void test_ext_ioctl_encoding(void)
{
    check(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE == 0xC00864BFu, "ioctl# SYNCOBJ_CREATE");
    check(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY == 0xC00864C0u, "ioctl# SYNCOBJ_DESTROY");
    check(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL == 0xC01064C5u, "ioctl# SYNCOBJ_SIGNAL");
    check(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET == 0xC01064C4u, "ioctl# SYNCOBJ_RESET");
    check(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL == 0xC01864CDu, "ioctl# SYNCOBJ_TIMELINE_SIGNAL");
    check(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT == 0xC03064CAu, "ioctl# SYNCOBJ_TIMELINE_WAIT");
    check(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT == 0xC02864C3u, "ioctl# SYNCOBJ_WAIT");
    check(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY == 0xC01864CBu, "ioctl# SYNCOBJ_QUERY");
    check(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER == 0xC02064CCu, "ioctl# SYNCOBJ_TRANSFER");
    check(NTASI_KMD_UAPI_IOCTL_GEM_CLOSE == 0x40086409u, "ioctl# GEM_CLOSE");
    check(NTASI_KMD_UAPI_IOCTL_GEM_MMAP == 0xC018644Bu, "ioctl# GEM_MMAP");
    check(NTASI_KMD_UAPI_IOCTL_GEM_MUNMAP == 0x4008644Cu, "ioctl# GEM_MUNMAP");

    /* Every one of the 9 real syncobj ioctls really is DRM_IOWR (dir=3,
     * READWRITE) in the real kernel header, including the ones that read
     * semantically write-only (DESTROY, RESET, SIGNAL) -- VERIFIED
     * drm.h:1219-1235, every DRM_IOCTL_SYNCOBJ_* line uses DRM_IOWR. */
    uint32_t syncobj_cmds[] = {
        NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE,  NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY,
        NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL,  NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET,
        NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT,
        NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT,    NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY,
        NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER,
    };
    for (size_t i = 0; i < sizeof(syncobj_cmds) / sizeof(syncobj_cmds[0]); i++) {
        uint32_t dir = syncobj_cmds[i] >> NTASI_KMD_UAPI_IOC_DIRSHIFT;
        check(dir == NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, "every DRM_IOCTL_SYNCOBJ_* is DRM_IOWR");
    }
}

/* -------------------------------------------------------------------------
 * ntasi_kmd_uapi_cmd_to_ctl(): every one of the 23 recognized cmds (11
 * PART-1 + 12 PART-2) must map to CTL(id) with in/out sizes matching the
 * cmd's own embedded dir; anything not in the table, and any NULL out-param,
 * must fail with -1 and must not write through the out-params.
 * ------------------------------------------------------------------------- */
struct cmd_to_ctl_case {
    const char *name;
    uint32_t drm_cmd;
    uint32_t id;
    uint32_t expect_in;
    uint32_t expect_out;
};

static void test_cmd_to_ctl(void)
{
    const struct cmd_to_ctl_case cases[] = {
        { "GET_PARAMS", NTASI_KMD_UAPI_IOCTL_GET_PARAMS, NTASI_KMD_UAPI_GET_PARAMS,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_get_params), 0 },
        { "GET_TIME", NTASI_KMD_UAPI_IOCTL_GET_TIME, NTASI_KMD_UAPI_GET_TIME,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_get_time), (uint32_t)sizeof(struct ntasi_kmd_uapi_get_time) },
        { "VM_CREATE", NTASI_KMD_UAPI_IOCTL_VM_CREATE, NTASI_KMD_UAPI_VM_CREATE,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_vm_create), (uint32_t)sizeof(struct ntasi_kmd_uapi_vm_create) },
        { "VM_DESTROY", NTASI_KMD_UAPI_IOCTL_VM_DESTROY, NTASI_KMD_UAPI_VM_DESTROY,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_vm_destroy), 0 },
        { "VM_BIND", NTASI_KMD_UAPI_IOCTL_VM_BIND, NTASI_KMD_UAPI_VM_BIND,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_vm_bind), 0 },
        { "GEM_CREATE", NTASI_KMD_UAPI_IOCTL_GEM_CREATE, NTASI_KMD_UAPI_GEM_CREATE,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_create), (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_create) },
        { "GEM_MMAP_OFFSET", NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET, NTASI_KMD_UAPI_GEM_MMAP_OFFSET,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_mmap_offset), (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_mmap_offset) },
        { "GEM_BIND_OBJECT", NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT, NTASI_KMD_UAPI_GEM_BIND_OBJECT,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_bind_object), (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_bind_object) },
        { "QUEUE_CREATE", NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, NTASI_KMD_UAPI_QUEUE_CREATE,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_queue_create), (uint32_t)sizeof(struct ntasi_kmd_uapi_queue_create) },
        { "QUEUE_DESTROY", NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY, NTASI_KMD_UAPI_QUEUE_DESTROY,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_queue_destroy), 0 },
        { "SUBMIT", NTASI_KMD_UAPI_IOCTL_SUBMIT, NTASI_KMD_UAPI_SUBMIT,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_submit), 0 },
        { "SYNCOBJ_CREATE", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, NTASI_KMD_UAPI_EXT_SYNCOBJ_CREATE,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_create), (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_create) },
        { "SYNCOBJ_DESTROY", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY, NTASI_KMD_UAPI_EXT_SYNCOBJ_DESTROY,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_destroy), (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_destroy) },
        { "SYNCOBJ_SIGNAL", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL, NTASI_KMD_UAPI_EXT_SYNCOBJ_SIGNAL,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_array), (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_array) },
        { "SYNCOBJ_RESET", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET, NTASI_KMD_UAPI_EXT_SYNCOBJ_RESET,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_array), (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_array) },
        { "SYNCOBJ_TIMELINE_SIGNAL", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL,
          NTASI_KMD_UAPI_EXT_SYNCOBJ_TIMELINE_SIGNAL,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array),
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array) },
        { "SYNCOBJ_TIMELINE_WAIT", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT,
          NTASI_KMD_UAPI_EXT_SYNCOBJ_TIMELINE_WAIT,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_timeline_wait),
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_timeline_wait) },
        { "SYNCOBJ_WAIT", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, NTASI_KMD_UAPI_EXT_SYNCOBJ_WAIT,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_wait), (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_wait) },
        { "SYNCOBJ_QUERY", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY, NTASI_KMD_UAPI_EXT_SYNCOBJ_QUERY,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array),
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array) },
        { "SYNCOBJ_TRANSFER", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER, NTASI_KMD_UAPI_EXT_SYNCOBJ_TRANSFER,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_transfer), (uint32_t)sizeof(struct ntasi_kmd_uapi_syncobj_transfer) },
        { "GEM_CLOSE", NTASI_KMD_UAPI_IOCTL_GEM_CLOSE, NTASI_KMD_UAPI_EXT_GEM_CLOSE,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_close), 0 },
        { "GEM_MMAP", NTASI_KMD_UAPI_IOCTL_GEM_MMAP, NTASI_KMD_UAPI_EXT_GEM_MMAP,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_mmap), (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_mmap) },
        { "GEM_MUNMAP", NTASI_KMD_UAPI_IOCTL_GEM_MUNMAP, NTASI_KMD_UAPI_EXT_GEM_MUNMAP,
          (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_munmap), 0 },
    };
    size_t i;

    check(sizeof(cases) / sizeof(cases[0]) == 23, "cmd_to_ctl case table covers all 23 recognized cmds");

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct cmd_to_ctl_case *c = &cases[i];
        uint32_t ctl = 0xDEADBEEFu, in_size = 0xDEADBEEFu, out_size = 0xDEADBEEFu;
        int rc = ntasi_kmd_uapi_cmd_to_ctl(c->drm_cmd, &ctl, &in_size, &out_size);

        if (rc != 0) {
            printf("kmd-uapi: FAIL cmd_to_ctl(%s) returned %d, expected 0\n", c->name, rc);
            exit(1);
        }
        if (ctl != NTASI_KMD_UAPI_CTL(c->id)) {
            printf("kmd-uapi: FAIL cmd_to_ctl(%s).ctl = 0x%" PRIX32 ", expected 0x%" PRIX32 "\n",
                   c->name, ctl, NTASI_KMD_UAPI_CTL(c->id));
            exit(1);
        }
        if (in_size != c->expect_in || out_size != c->expect_out) {
            printf("kmd-uapi: FAIL cmd_to_ctl(%s) in=%" PRIu32 " out=%" PRIu32
                   ", expected in=%" PRIu32 " out=%" PRIu32 "\n",
                   c->name, in_size, out_size, c->expect_in, c->expect_out);
            exit(1);
        }
    }

    /* Unrecognized cmd: -1, and must not touch the out-params. */
    {
        uint32_t ctl = 0x11111111u, in_size = 0x22222222u, out_size = 0x33333333u;
        int rc = ntasi_kmd_uapi_cmd_to_ctl(0xDEADBEEFu, &ctl, &in_size, &out_size);
        check(rc == -1, "cmd_to_ctl unknown cmd -> -1");
        check(ctl == 0x11111111u, "cmd_to_ctl unknown cmd leaves *ctl untouched");
        check(in_size == 0x22222222u, "cmd_to_ctl unknown cmd leaves *in_size untouched");
        check(out_size == 0x33333333u, "cmd_to_ctl unknown cmd leaves *out_size untouched");
    }

    /* Zero is never a valid recognized cmd (dir=0,type=0,nr=0,size=0 -- not
     * in the table). */
    {
        uint32_t ctl, in_size, out_size;
        check(ntasi_kmd_uapi_cmd_to_ctl(0u, &ctl, &in_size, &out_size) == -1, "cmd_to_ctl(0) -> -1");
    }

    /* NULL out-param handling. */
    {
        uint32_t ctl, in_size, out_size;
        check(ntasi_kmd_uapi_cmd_to_ctl(NTASI_KMD_UAPI_IOCTL_SUBMIT, NULL, &in_size, &out_size) == -1,
              "cmd_to_ctl NULL ctl -> -1");
        check(ntasi_kmd_uapi_cmd_to_ctl(NTASI_KMD_UAPI_IOCTL_SUBMIT, &ctl, NULL, &out_size) == -1,
              "cmd_to_ctl NULL in_size -> -1");
        check(ntasi_kmd_uapi_cmd_to_ctl(NTASI_KMD_UAPI_IOCTL_SUBMIT, &ctl, &in_size, NULL) == -1,
              "cmd_to_ctl NULL out_size -> -1");
    }
}

/* -------------------------------------------------------------------------
 * Submit-descriptor round-trip: builds a drm_asahi_submit exactly as a UMD
 * would -- a fixed drm_asahi_submit struct whose `syncs`/`cmdbuf` fields are
 * user pointers to out-of-line arrays (2 in-syncs + 1 out-sync, and one
 * cmd_header standing in for a one-command cmdbuf) -- then round-trips the
 * fixed struct through a raw byte buffer (simulating the kernel's
 * copy_from_user/copy_to_user of the ioctl argument) and checks every field,
 * every raw byte offset, and that the out-of-line pointers still resolve to
 * the original, untouched data.
 * ------------------------------------------------------------------------- */
static void test_submit_roundtrip(void)
{
    struct ntasi_kmd_uapi_sync syncs[3];
    struct ntasi_kmd_uapi_cmd_header cmdbuf_hdr;
    struct ntasi_kmd_uapi_submit submit, submit_back;
    uint8_t wire[sizeof(struct ntasi_kmd_uapi_submit)];

    syncs[0].sync_type = NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ;
    syncs[0].handle = 11;
    syncs[0].timeline_value = 100;
    syncs[1].sync_type = NTASI_KMD_UAPI_SYNC_SYNCOBJ;
    syncs[1].handle = 12;
    syncs[1].timeline_value = 0;
    syncs[2].sync_type = NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ; /* the 1 out-sync */
    syncs[2].handle = 13;
    syncs[2].timeline_value = 101;

    cmdbuf_hdr.cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    cmdbuf_hdr.size = 0; /* no payload body modeled in this seam */
    cmdbuf_hdr.vdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    cmdbuf_hdr.cdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;

    memset(&submit, 0, sizeof(submit));
    submit.syncs = (uint64_t)(uintptr_t)syncs;
    submit.cmdbuf = (uint64_t)(uintptr_t)&cmdbuf_hdr;
    submit.flags = 0;
    submit.queue_id = 7;
    submit.in_sync_count = 2;  /* syncs[0..1] */
    submit.out_sync_count = 1; /* syncs[2] */
    submit.cmdbuf_size = (uint32_t)sizeof(cmdbuf_hdr);
    submit.pad = 0;

    /* "Over the wire": exactly what an ioctl(2) copy_from_user would do. */
    memcpy(wire, &submit, sizeof(submit));

    /* Confirm the raw bytes landed at the offsets the header pins, not just
     * that a same-compiler struct copy is self-consistent. */
    {
        uint64_t syncs_le, cmdbuf_le;
        uint32_t flags_le, queue_id_le, in_le, out_le, cbsize_le, pad_le;
        memcpy(&syncs_le, wire + 0, 8);
        memcpy(&cmdbuf_le, wire + 8, 8);
        memcpy(&flags_le, wire + 16, 4);
        memcpy(&queue_id_le, wire + 20, 4);
        memcpy(&in_le, wire + 24, 4);
        memcpy(&out_le, wire + 28, 4);
        memcpy(&cbsize_le, wire + 32, 4);
        memcpy(&pad_le, wire + 36, 4);

        check(syncs_le == submit.syncs, "wire offset 0 == syncs");
        check(cmdbuf_le == submit.cmdbuf, "wire offset 8 == cmdbuf");
        check(flags_le == submit.flags, "wire offset 16 == flags");
        check(queue_id_le == 7, "wire offset 20 == queue_id");
        check(in_le == 2, "wire offset 24 == in_sync_count");
        check(out_le == 1, "wire offset 28 == out_sync_count");
        check(cbsize_le == sizeof(cmdbuf_hdr), "wire offset 32 == cmdbuf_size");
        check(pad_le == 0, "wire offset 36 == pad");
    }

    /* "Back over the wire": copy_to_user into a fresh struct, as the KMD's
     * ioctl dispatcher would round-trip an in/out argument. */
    memset(&submit_back, 0xAA, sizeof(submit_back)); /* poison, catch any missed field */
    memcpy(&submit_back, wire, sizeof(wire));
    check(memcmp(&submit, &submit_back, sizeof(submit)) == 0, "submit struct round-trip byte-identical");

    check(submit_back.queue_id == 7, "round-trip queue_id");
    check(submit_back.in_sync_count == 2, "round-trip in_sync_count");
    check(submit_back.out_sync_count == 1, "round-trip out_sync_count");
    check(submit_back.cmdbuf_size == sizeof(cmdbuf_hdr), "round-trip cmdbuf_size");

    /* The out-of-line arrays were never touched -- they're reachable through
     * the round-tripped pointers, exactly as the real userptr contract
     * requires (asahi_drm.h:421-425, :704-717). */
    {
        struct ntasi_kmd_uapi_sync *in_syncs = (struct ntasi_kmd_uapi_sync *)(uintptr_t)submit_back.syncs;
        struct ntasi_kmd_uapi_sync *out_syncs = in_syncs + submit_back.in_sync_count;
        struct ntasi_kmd_uapi_cmd_header *hdr = (struct ntasi_kmd_uapi_cmd_header *)(uintptr_t)submit_back.cmdbuf;

        check(in_syncs[0].sync_type == NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ, "roundtrip in_sync[0].type");
        check(in_syncs[0].handle == 11, "roundtrip in_sync[0].handle");
        check(in_syncs[0].timeline_value == 100, "roundtrip in_sync[0].timeline_value");
        check(in_syncs[1].sync_type == NTASI_KMD_UAPI_SYNC_SYNCOBJ, "roundtrip in_sync[1].type");
        check(in_syncs[1].handle == 12, "roundtrip in_sync[1].handle");
        check(out_syncs[0].handle == 13, "roundtrip out_sync[0].handle");
        check(out_syncs[0].timeline_value == 101, "roundtrip out_sync[0].timeline_value");

        check(hdr->cmd_type == NTASI_KMD_UAPI_CMD_RENDER, "roundtrip cmdbuf hdr.cmd_type");
        check(hdr->vdm_barrier == NTASI_KMD_UAPI_BARRIER_NONE, "roundtrip cmdbuf hdr.vdm_barrier");
        check(hdr->cdm_barrier == NTASI_KMD_UAPI_BARRIER_NONE, "roundtrip cmdbuf hdr.cdm_barrier");
    }
}

/* -------------------------------------------------------------------------
 * G13X (multi-cluster/multi-die) coherency selection, pinned distinct from
 * G13G -- guards against a regression like the earlier "needs_g13x_coherency
 * defaulted wrong" bug (this project's companion userspace work,
 * gpu/d3d12-agx/dxil2agx: the --g13x-coherency CLI flag / agx_shader_key.dev
 * .needs_g13x_coherency, which selects one bit of the AGX ATOMIC instruction
 * encoding).
 *
 * SCOPE NOTE: `needs_g13x_coherency` itself is entirely a mesa/UMD-side
 * shader-compiler concern (agx_shader_key), out of scope for this
 * driver-core ABI-mirror seam per its own file header ("byte-exact mirror
 * of ... asahi_drm.h", "no MMIO/UEFI/WDK deps; pure structs, enums, and one
 * pure function"). What DOES belong to this KMD-owned ABI is the
 * `ntasi_kmd_uapi_params_global.num_clusters_total` / `.gpu_generation`
 * fields the UMD reads via GET_PARAMS and uses to DERIVE that bit -- so this
 * test pins that the KMD-reported topology values for T8103 vs. T600x
 * produce the correct G13G-vs-G13X classification, mirroring (not calling --
 * this seam has no mesa dependency) the real classifier:
 *
 *   Asahi mesa worktree "mesa-agx-failclosed-g15-g17",
 *   src/asahi/lib/agx_chip.c:8-26, agx_chip_from_params():
 *     if (num_clusters_total == 0 || num_clusters_total > DRM_ASAHI_MAX_CLUSTERS)
 *         return AGX_CHIP_UNKNOWN;
 *     switch (gpu_generation) {
 *     case 13: return num_clusters_total > 1 ? AGX_CHIP_G13X : AGX_CHIP_G13G;
 *     case 14: return num_clusters_total > 1 ? AGX_CHIP_G14X : AGX_CHIP_G14G;
 *     default: return AGX_CHIP_UNKNOWN;
 *     }
 *
 * The GPU (not CPU) cluster/die counts fed into it below are sourced from
 * m1n1's own fuse-leakage power tables, the only place in this workspace's
 * m1n1 checkout that enumerates GPU cluster counts per chip_id:
 *
 *   src/kboot_gpu.c:136-141 (calc_power_t8103): `get_core_counts(&core_count,
 *     1, max_cores)` -- T8103 is called with nclusters == 1 hard-coded, i.e.
 *     ONE GPU cluster, one die (calc_power_t8103 never sets `ndies`, whose
 *     caller-side default is 1 -- kboot_gpu.c:176).
 *   src/kboot_gpu.c:185-211 (calc_power_t600x, T6000/T6001/T6002 cases):
 *     `case T6002: ndies = 2; nclusters += 4;` -- falls through to --
 *     `case T6001: nclusters += 2;` -- falls through to --
 *     `case T6000: nclusters += 2; ...`
 *     i.e. T6000 (M1 Pro) = 2 clusters/1 die, T6001 (M1 Max) = 2+2 = 4
 *     clusters/1 die, T6002 (M1 Ultra) = 4+2+2 = 8 clusters/2 dies. These
 *     also match the publicly documented GPU core counts (nclusters *
 *     ncores==8 cores/cluster, kboot_gpu.c:208): M1 Pro 16-core, M1 Max
 *     32-core, M1 Ultra 64-core GPU.
 *
 * gpu_generation for every one of these chips is 13 (G13 family) --
 * consistent with this repo's own agx-initdata-core, whose
 * ntasi_agx_initdata_ver_g13 (gen=13) is the T8103 AND T600x selector (see
 * agx-initdata-core/test_agx_initdata.c's test_t600x_uses_g13_selector()).
 */

enum test_agx_chip_class {
    TEST_AGX_CHIP_G13G,
    TEST_AGX_CHIP_G13X,
    TEST_AGX_CHIP_G14G,
    TEST_AGX_CHIP_G14X,
    TEST_AGX_CHIP_UNKNOWN,
};

/* Local mirror of agx_chip_from_params() (cited above) -- deliberately NOT
 * exported from kmd_uapi.h/.c: that header's charter is a byte-exact
 * asahi_drm.h ABI mirror plus the one ioctl-number pure function, and this
 * classification logic belongs to the UMD, not the KMD ABI. Kept here,
 * test-only, purely to pin the KMD-reported params fields against the
 * classification a real UMD would derive from them. */
static enum test_agx_chip_class test_agx_chip_from_params(const struct ntasi_kmd_uapi_params_global *p)
{
    if (p->num_clusters_total == 0 || p->num_clusters_total > NTASI_KMD_UAPI_MAX_CLUSTERS)
        return TEST_AGX_CHIP_UNKNOWN;
    switch (p->gpu_generation) {
    case 13:
        return p->num_clusters_total > 1 ? TEST_AGX_CHIP_G13X : TEST_AGX_CHIP_G13G;
    case 14:
        return p->num_clusters_total > 1 ? TEST_AGX_CHIP_G14X : TEST_AGX_CHIP_G14G;
    default:
        return TEST_AGX_CHIP_UNKNOWN;
    }
}

static void test_g13x_coherency_chip_classification(void)
{
    struct ntasi_kmd_uapi_params_global p;

    memset(&p, 0, sizeof(p));

    /* T8103 (M1, base): 1 GPU cluster, 1 die (kboot_gpu.c:136-141) -> G13G,
     * i.e. needs_g13x_coherency == false in the real UMD. This is the
     * regression case: an earlier bug defaulted this wrong. */
    p.gpu_generation = 13;
    p.num_dies = 1;
    p.num_clusters_total = 1;
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_G13G, "t8103: G13G (single cluster)");

    /* T6000 (M1 Pro): 2 GPU clusters, 1 die (kboot_gpu.c:194-195) -> G13X. */
    p.gpu_generation = 13;
    p.num_dies = 1;
    p.num_clusters_total = 2;
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_G13X, "t6000 (M1 Pro): G13X (multi-cluster)");

    /* T6001 (M1 Max): 4 GPU clusters, 1 die (kboot_gpu.c:192-195, 2+2) -> G13X. */
    p.gpu_generation = 13;
    p.num_dies = 1;
    p.num_clusters_total = 4;
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_G13X, "t6001 (M1 Max): G13X (multi-cluster)");

    /* T6002 (M1 Ultra): 8 GPU clusters, 2 dies (kboot_gpu.c:186-195,
     * 4+2+2) -> G13X (both multi-cluster AND multi-die -- this project's own
     * research notes M1 Ultra satisfies needs_g13x_coherency via EITHER
     * condition, and this classifier's `num_clusters_total > 1` alone
     * already covers it without needing to consult num_dies separately). */
    p.gpu_generation = 13;
    p.num_dies = 2;
    p.num_clusters_total = 8;
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_G13X, "t6002 (M1 Ultra): G13X (multi-cluster + multi-die)");

    /* Cross-generation consistency: the SAME num_clusters_total > 1 rule
     * applies identically at gpu_generation 14 (G14X, e.g. T6020/T6021/T6022
     * -- this repo's agx-initdata-core already models exactly this pair,
     * ntasi_agx_initdata_ver_g14 vs. _g14x) -- pinning that the classifier
     * is generation-parameterized, not a G13-only special case. */
    p.gpu_generation = 14;
    p.num_dies = 1;
    p.num_clusters_total = 1;
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_G14G, "g14 single-cluster: G14G");
    p.num_clusters_total = 2;
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_G14X, "g14 multi-cluster: G14X");

    /* T6020 (M2 Pro) specifically, explicitly labeled and cited -- mirroring
     * the individually-cited T8103/T6000/T6001/T6002 checks above rather
     * than resting on the generic "g14 multi-cluster" case just above.
     * `~/Developer/m1n1` (windows branch) `src/kboot_gpu.c:259-260`,
     * `calc_power_t600x()`: `case T6020: nclusters = 2;` -- UNCONDITIONAL
     * (no ADT read, no CPU-bin branch: both the 10-core and 12-core M2 Pro
     * CPU bins share this GPU cluster count, since GPU cluster count is a
     * separate axis from CPU bin) and matches the SAME function's T8112 arm
     * one case above it (`nclusters = 1`, line 211) for contrast -- T6020 is
     * definitively multi-cluster where base M2 (T8112) is not. Combined
     * with Mesa's `agx_chip_from_params()` (`case 14: return
     * params->num_clusters_total > 1 ? AGX_CHIP_G14X : AGX_CHIP_G14G;`,
     * already cited at this file's header) this means every real T6020 unit
     * -- both M2 Pro CPU bins, both j414s (14") and j416s (16") chassis --
     * is G14X, never G14G. See drivers/AppleAgxGpu/README.md. */
    p.gpu_generation = 14;
    p.num_dies = 1;
    p.num_clusters_total = 2;
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_G14X,
          "t6020 (M2 Pro, both CPU bins): G14X (kboot_gpu.c:259-260, unconditional nclusters=2)");

    /* Boundary/error cases, mirroring agx_chip_from_params()'s own guard. */
    p.gpu_generation = 13;
    p.num_clusters_total = 0;
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_UNKNOWN, "num_clusters_total == 0: UNKNOWN");
    p.num_clusters_total = NTASI_KMD_UAPI_MAX_CLUSTERS;
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_G13X, "num_clusters_total == MAX_CLUSTERS: still classifiable");
    p.num_clusters_total = NTASI_KMD_UAPI_MAX_CLUSTERS + 1;
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_UNKNOWN, "num_clusters_total > MAX_CLUSTERS: UNKNOWN");
    p.num_clusters_total = 1;
    p.gpu_generation = 12; /* no known chip is gen 12 */
    check(test_agx_chip_from_params(&p) == TEST_AGX_CHIP_UNKNOWN, "unknown gpu_generation: UNKNOWN");
}

int main(void)
{
    test_sizes_offsets();
    test_enum_values();
    test_ioctl_encoding();
    test_ext_ioctl_encoding();
    test_cmd_to_ctl();
    test_submit_roundtrip();
    test_g13x_coherency_chip_classification();
    printf("kmd-uapi: ABI contract (11-ioctl surface + %u-id Windows syncobj/GEM extension) passed\n",
           NTASI_KMD_UAPI_EXT_IOCTL_ID_COUNT);
    return 0;
}
