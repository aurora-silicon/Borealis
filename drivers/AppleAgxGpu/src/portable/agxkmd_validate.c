/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agxkmd_validate.h"

#include <stdbool.h>
#include <stddef.h>

/* NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS: the syncobj wait ioctls' count_handles
 * is bounded by kmd-syncobj-core's own waiter capacity, since
 * ../driver/ioctl_sync.c hands the decoded array straight to
 * ntasi_kmd_syncobj_wait_begin(). This is the one place PART 2 validation
 * genuinely depends on kmd-syncobj-core's shape rather than just the uapi
 * struct's own fields. */
#include "../../cores/kmd-syncobj-core/kmd_syncobj.h"

/* Bit masks mirrored from kmd_uapi.h's enums (asahi_drm.h flag bits, cited
 * there); repeated here as literal masks so this file validates against the
 * *documented* bit positions rather than re-deriving them from the enum
 * arithmetic a second time. */
#define AGXKMD_GEM_FLAGS_MASK 0x3u                /* WRITEBACK | VM_PRIVATE */
#define AGXKMD_GEM_VM_PRIVATE_BIT 0x2u
#define AGXKMD_BIND_FLAGS_MASK 0xFu                /* UNBIND|READ|WRITE|SINGLE_PAGE */
#define AGXKMD_BIND_UNBIND_BIT 0x1u
#define AGXKMD_BIND_OBJECT_FLAGS_MASK 0x1u          /* USAGE_TIMESTAMPS */
#define AGXKMD_SYNCOBJ_CREATE_FLAGS_MASK 0x1u        /* CREATE_SIGNALED */
#define AGXKMD_SYNCOBJ_WAIT_FLAGS_MASK 0xFu          /* ALL|FOR_SUBMIT|AVAILABLE|DEADLINE */
#define AGXKMD_SYNCOBJ_QUERY_FLAGS_MASK 0x1u          /* LAST_SUBMITTED */

/* ================= PART 1: pinned asahi ioctls ================= */

int agxkmd_validate_get_params(const struct ntasi_kmd_uapi_get_params *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->param_group != 0 || a->pad != 0) /* both MBZ, kmd_uapi.h:229-230 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->pointer == 0 || a->size == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_get_time(const struct ntasi_kmd_uapi_get_time *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->flags != 0) /* MBZ, kmd_uapi.h:472 */
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_vm_create(const struct ntasi_kmd_uapi_vm_create *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0) /* MBZ, kmd_uapi.h:245 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->kernel_start >= a->kernel_end)
        return AGXKMD_ERR_ARGUMENT;
    if ((a->kernel_start % NTASI_AGX_UAT_PAGE_SIZE) != 0 ||
        (a->kernel_end % NTASI_AGX_UAT_PAGE_SIZE) != 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->kernel_start < AGXKMD_VM_USER_START || a->kernel_end > AGXKMD_VM_USER_END ||
        a->kernel_end - a->kernel_start < AGXKMD_VM_KERNEL_MIN_SIZE)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_vm_destroy(const struct ntasi_kmd_uapi_vm_destroy *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0) /* MBZ, kmd_uapi.h:256 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->vm_id == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_vm_bind_header(const struct ntasi_kmd_uapi_vm_bind *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0) /* MBZ, kmd_uapi.h:325 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->vm_id == 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->num_binds > AGXKMD_MAX_BIND_OPS_PER_CALL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->stride < sizeof(struct ntasi_kmd_uapi_gem_bind_op)) /* forward-compat rule: stride
                                                                 * may only grow (asahi_drm.h's
                                                                 * own extensibility law) */
        return AGXKMD_ERR_ARGUMENT;
    if (a->num_binds != 0 && a->userptr == 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->num_binds != 0) {
        uint64_t last_offset = (uint64_t)(a->num_binds - 1u) * a->stride;
        if (a->userptr > UINT64_MAX - last_offset - sizeof(struct ntasi_kmd_uapi_gem_bind_op))
            return AGXKMD_ERR_ARGUMENT;
    }
    return AGXKMD_OK;
}

int agxkmd_validate_gem_bind_op(const struct ntasi_kmd_uapi_gem_bind_op *op)
{
    if (op == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if ((op->flags & ~AGXKMD_BIND_FLAGS_MASK) != 0)
        return AGXKMD_ERR_ARGUMENT;
    if ((op->offset % NTASI_AGX_UAT_PAGE_SIZE) != 0 || (op->range % NTASI_AGX_UAT_PAGE_SIZE) != 0 ||
        (op->addr % NTASI_AGX_UAT_PAGE_SIZE) != 0) /* struct comment: "page-size aligned" x3 */
        return AGXKMD_ERR_ARGUMENT;
    bool unbind = (op->flags & AGXKMD_BIND_UNBIND_BIT) != 0;
    if (op->range == 0)
        return AGXKMD_ERR_ARGUMENT;
    if (op->addr > UINT64_MAX - op->range)
        return AGXKMD_ERR_ARGUMENT;
    if (unbind) {
        /* Linux Asahi do_gem_unbind(): UNBIND is the only permitted flag
         * and offset/handle are MBZ, even though the uapi field comment only
         * says the handle is "unused". */
        if (op->flags != AGXKMD_BIND_UNBIND_BIT || op->handle != 0 || op->offset != 0)
            return AGXKMD_ERR_ARGUMENT;
    } else {
        if (op->handle == 0)
            return AGXKMD_ERR_ARGUMENT;
        if ((op->flags & (NTASI_KMD_UAPI_BIND_READ | NTASI_KMD_UAPI_BIND_WRITE)) == 0)
            return AGXKMD_ERR_ARGUMENT;
    }
    return AGXKMD_OK;
}

int agxkmd_validate_gem_create(const struct ntasi_kmd_uapi_gem_create *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0) /* MBZ, kmd_uapi.h:274 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->size == 0)
        return AGXKMD_ERR_ARGUMENT;
    if ((a->flags & ~AGXKMD_GEM_FLAGS_MASK) != 0)
        return AGXKMD_ERR_ARGUMENT;
    if ((a->flags & AGXKMD_GEM_VM_PRIVATE_BIT) != 0 && a->vm_id == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_gem_mmap_offset(const struct ntasi_kmd_uapi_gem_mmap_offset *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->flags != 0) /* MBZ, kmd_uapi.h:286 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->handle == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_gem_bind_object(const struct ntasi_kmd_uapi_gem_bind_object *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->op != NTASI_KMD_UAPI_BIND_OBJECT_OP_BIND && a->op != NTASI_KMD_UAPI_BIND_OBJECT_OP_UNBIND)
        return AGXKMD_ERR_ARGUMENT;
    if ((a->flags & ~AGXKMD_BIND_OBJECT_FLAGS_MASK) != 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->vm_id != 0) /* MBZ currently, kmd_uapi.h:351 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0) /* MBZ, kmd_uapi.h:355 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->op == NTASI_KMD_UAPI_BIND_OBJECT_OP_BIND && a->handle == 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->op == NTASI_KMD_UAPI_BIND_OBJECT_OP_UNBIND && a->object_handle == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_queue_create(const struct ntasi_kmd_uapi_queue_create *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->flags != 0) /* MBZ, kmd_uapi.h:388 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->vm_id == 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->priority > NTASI_KMD_UAPI_PRIORITY_REALTIME)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_queue_destroy(const struct ntasi_kmd_uapi_queue_destroy *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0) /* MBZ, kmd_uapi.h:404 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->queue_id == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_submit_header(const struct ntasi_kmd_uapi_submit *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->flags != 0 || a->pad != 0) /* both MBZ, kmd_uapi.h:453,458 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->queue_id == 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->cmdbuf_size == 0 || a->cmdbuf_size > AGXKMD_MAX_CMDBUF_BYTES)
        return AGXKMD_ERR_ARGUMENT;
    if (a->cmdbuf == 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->in_sync_count > AGXKMD_MAX_SYNCS_PER_SUBMIT ||
        a->out_sync_count > AGXKMD_MAX_SYNCS_PER_SUBMIT)
        return AGXKMD_ERR_ARGUMENT;
    if ((a->in_sync_count != 0 || a->out_sync_count != 0) && a->syncs == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_cmd_header(const struct ntasi_kmd_uapi_cmd_header *h, uint32_t remaining_bytes)
{
    if (h == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (h->cmd_type > NTASI_KMD_UAPI_SET_COMPUTE_ATTACHMENTS)
        return AGXKMD_ERR_ARGUMENT;
    if (remaining_bytes < sizeof(struct ntasi_kmd_uapi_cmd_header))
        return AGXKMD_ERR_ARGUMENT;
    if ((uint32_t)h->size > remaining_bytes - (uint32_t)sizeof(struct ntasi_kmd_uapi_cmd_header))
        return AGXKMD_ERR_ARGUMENT;
    /* vdm_barrier/cdm_barrier: BARRIER_NONE or an index into commands already
     * seen earlier in THIS submission's subqueue. Whether a non-NONE value
     * is in range depends on how many TA/3D vs CDM commands have been walked
     * so far in the same cmdbuf -- that is running state ../driver/
     * agx_submit_plan's two-pass cmdbuf walker owns, not a single-header
     * pure check. */
    return AGXKMD_OK;
}

int agxkmd_validate_sync_entry(const struct ntasi_kmd_uapi_sync *s)
{
    if (s == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (s->sync_type != NTASI_KMD_UAPI_SYNC_SYNCOBJ && s->sync_type != NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ)
        return AGXKMD_ERR_ARGUMENT;
    if (s->handle == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

/* ================= PART 2: Windows-extension ioctls ================= */

int agxkmd_validate_syncobj_create(const struct ntasi_kmd_uapi_syncobj_create *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if ((a->flags & ~AGXKMD_SYNCOBJ_CREATE_FLAGS_MASK) != 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_syncobj_destroy(const struct ntasi_kmd_uapi_syncobj_destroy *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->handle == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_syncobj_array(const struct ntasi_kmd_uapi_syncobj_array *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->count_handles == 0 || a->count_handles > AGXKMD_MAX_SYNCS_PER_SUBMIT)
        return AGXKMD_ERR_ARGUMENT;
    if (a->handles == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_syncobj_wait(const struct ntasi_kmd_uapi_syncobj_wait *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0)
        return AGXKMD_ERR_ARGUMENT;
    if ((a->flags & ~AGXKMD_SYNCOBJ_WAIT_FLAGS_MASK) != 0)
        return AGXKMD_ERR_ARGUMENT;
    /* WAIT_AVAILABLE / WAIT_DEADLINE are structurally valid (real uapi bits)
     * but kmd-syncobj-core's logical-time model does not implement them
     * (kmd_syncobj.h "MODEL SHAPE" / wait-flags comment) -- ../driver/
     * ioctl_sync.c must reject or degrade those two at the driver layer;
     * this function only enforces ABI shape. */
    if (a->count_handles == 0 || a->count_handles > NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS)
        return AGXKMD_ERR_ARGUMENT;
    if (a->handles == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_syncobj_timeline_wait(const struct ntasi_kmd_uapi_syncobj_timeline_wait *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0)
        return AGXKMD_ERR_ARGUMENT;
    if ((a->flags & ~AGXKMD_SYNCOBJ_WAIT_FLAGS_MASK) != 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->count_handles == 0 || a->count_handles > NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS)
        return AGXKMD_ERR_ARGUMENT;
    if (a->handles == 0 || a->points == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_syncobj_timeline_array(const struct ntasi_kmd_uapi_syncobj_timeline_array *a,
                                            bool is_query)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->count_handles == 0 || a->count_handles > AGXKMD_MAX_SYNCS_PER_SUBMIT)
        return AGXKMD_ERR_ARGUMENT;
    if (a->handles == 0 || a->points == 0)
        return AGXKMD_ERR_ARGUMENT;
    if (is_query) {
        if ((a->flags & ~AGXKMD_SYNCOBJ_QUERY_FLAGS_MASK) != 0)
            return AGXKMD_ERR_ARGUMENT;
    } else { /* TIMELINE_SIGNAL: flags MBZ */
        if (a->flags != 0)
            return AGXKMD_ERR_ARGUMENT;
    }
    return AGXKMD_OK;
}

int agxkmd_validate_syncobj_transfer(const struct ntasi_kmd_uapi_syncobj_transfer *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->flags != 0 || a->pad != 0) /* both MBZ, kmd_uapi.h:752-753 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->src_handle == 0 || a->dst_handle == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_gem_close(const struct ntasi_kmd_uapi_gem_close *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->handle == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_gem_mmap(const struct ntasi_kmd_uapi_gem_mmap *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->flags != 0) /* MBZ, kmd_uapi.h:783 */
        return AGXKMD_ERR_ARGUMENT;
    if (a->handle == 0)
        return AGXKMD_ERR_ARGUMENT;
    if ((a->fixed_va % NTASI_AGX_UAT_PAGE_SIZE) != 0) /* 0 (KMD picks) is a multiple of anything */
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}

int agxkmd_validate_gem_munmap(const struct ntasi_kmd_uapi_gem_munmap *a)
{
    if (a == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (a->pad != 0)
        return AGXKMD_ERR_ARGUMENT;
    if (a->handle == 0)
        return AGXKMD_ERR_ARGUMENT;
    return AGXKMD_OK;
}
