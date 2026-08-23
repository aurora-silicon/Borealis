/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "ntagx_shim.h"

#include <stdlib.h> /* malloc/free -- the one host allocation this module performs, per GEM_CREATE */
#include <string.h> /* memcpy/memset */

/*
 * Implementation notes (design rationale not repeated in the header):
 *
 * "USER POINTER" FIELDS ARE ORDINARY HOST POINTERS. Every uapi struct field
 * documented as a "user pointer" (get_params::pointer, vm_bind::userptr,
 * submit::syncs/cmdbuf, syncobj_array::handles, syncobj_timeline_array::
 * handles/points, syncobj_wait::handles, syncobj_timeline_wait::handles/
 * points) is cast straight back to a host pointer with `(T *)(uintptr_t)x`
 * and dereferenced directly. A real KMD would probe/copy across a real
 * user/kernel address-space boundary; this shim has none (there is exactly
 * one address space, shared by "caller" and "KMD").
 *
 * SYNCOBJ IOCTLS ARE THIN WRAPPERS. Every SYNCOBJ_* handler below does
 * argument marshalling (struct <-> kmd-syncobj-core call) and nothing more
 * -- no signal/wait/transfer logic is reimplemented here, per this task's
 * "reuse kmd-syncobj-core rather than reimplementing it".
 *
 * WAIT/TIMELINE_WAIT NEVER BLOCK. Both are `wait_begin()` + one evaluation
 * + `wait_cancel()` -- a single, immediate poll against current state, not
 * a parked kernel thread (there are no threads here). See ntagx_shim.h's
 * file header for the full rationale and the ERR_WOULD_BLOCK contract.
 */

/* --- table lookups (1-based ids, matching kmd-syncobj-core's convention) - */

static struct ntagx_shim_bo *find_bo(struct ntagx_shim_device *dev, uint32_t handle)
{
    if (handle == 0 || handle > NTAGX_SHIM_MAX_BOS)
        return NULL;
    return dev->bos[handle - 1].in_use ? &dev->bos[handle - 1] : NULL;
}

static struct ntagx_shim_vm *find_vm(struct ntagx_shim_device *dev, uint32_t vm_id)
{
    if (vm_id == 0 || vm_id > NTAGX_SHIM_MAX_VMS)
        return NULL;
    return dev->vms[vm_id - 1].in_use ? &dev->vms[vm_id - 1] : NULL;
}

static struct ntagx_shim_queue *find_queue(struct ntagx_shim_device *dev, uint32_t queue_id)
{
    if (queue_id == 0 || queue_id > NTAGX_SHIM_MAX_QUEUES)
        return NULL;
    return dev->queues[queue_id - 1].in_use ? &dev->queues[queue_id - 1] : NULL;
}

/* --- kmd-syncobj-core status/result translation ------------------------- */

static int map_syncobj_rc(int rc)
{
    switch (rc) {
    case NTASI_KMD_SYNCOBJ_OK:
        return NTAGX_SHIM_OK;
    case NTASI_KMD_SYNCOBJ_ERR_ARGUMENT:
        return NTAGX_SHIM_ERR_BAD_ARG;
    case NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND:
        return NTAGX_SHIM_ERR_NOT_FOUND;
    case NTASI_KMD_SYNCOBJ_ERR_NO_SPACE:
        return NTAGX_SHIM_ERR_NO_SPACE;
    case NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND:
        return NTAGX_SHIM_ERR_BAD_ARG; /* "wrong syncobj kind", see ntagx_shim.h BAD_ARG doc */
    default:
        return NTAGX_SHIM_ERR_BAD_ARG;
    }
}

static int wait_result_to_status(enum ntasi_kmd_syncobj_wait_result r)
{
    switch (r) {
    case NTASI_KMD_SYNCOBJ_WAIT_SATISFIED:
        return NTAGX_SHIM_OK;
    case NTASI_KMD_SYNCOBJ_WAIT_TIMEOUT:
        return NTAGX_SHIM_ERR_TIMEOUT;
    case NTASI_KMD_SYNCOBJ_WAIT_ENOENT:
        return NTAGX_SHIM_ERR_WAIT_ENOENT;
    case NTASI_KMD_SYNCOBJ_WAIT_PENDING:
    default:
        return NTAGX_SHIM_ERR_WOULD_BLOCK;
    }
}

/* FAKE translation, no wall-clock relationship: see ntagx_shim.h file
 * header "SIMPLIFICATIONS". INT64_MAX mirrors hk_queue.c:901-903's own
 * "infinite" idiom; any other value is used verbatim as an absolute tick
 * on kmd-syncobj-core's logical clock. */
static uint64_t map_timeout_to_deadline_tick(int64_t timeout_nsec)
{
    if (timeout_nsec == INT64_MAX)
        return NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE;
    if (timeout_nsec < 0)
        return 0;
    return (uint64_t)timeout_nsec;
}

/* --- GET_PARAMS: the fake hardware-params block -------------------------- */

void ntagx_shim_fake_params(struct ntasi_kmd_uapi_params_global *out)
{
    uint32_t i;

    if (out == NULL)
        return;

    /* --- FAKE. FAKE. FAKE. -----------------------------------------------
     * None of these values are measured from, or claim to represent, any
     * real Apple SoC (T8103/G13 or otherwise) -- see the "GET_PARAMS
     * returns ... FAKE" bullet in ntagx_shim.h. Every field below is
     * either an out-of-range/BCD-invalid sentinel or an obviously-round
     * placeholder, chosen so it can never be mistaken for a real
     * gpu_generation/variant/revision/chip_id even out of context (e.g. in
     * a hex dump): 0xFEEDFACE is a well-known "this is fake" magic number,
     * gpu_revision=0xFF is not a valid BCD digit pair, gpu_variant='?' is
     * not a real variant letter, max_frequency_khz=1 is not a plausible
     * clock. The point of this block is to let GET_PARAMS return
     * *something* structurally valid (right size, right offsets -- see
     * kmd_uapi.h's own _Static_assert pins) so UMD initialization can
     * proceed with no GPU present, never to stand in for real hardware
     * data.
     *
     * ONE EXCEPTION, CALLED OUT EXPLICITLY: gpu_generation. This shim was
     * originally built consumer-agnostic and used the same "obviously
     * impossible" idiom here too (0 -- no real Apple GPU generation is
     * 0). honeykrisp's UMD (agx_chip.c:agx_chip_from_params(), Mesa
     * `worktrees/mesa-agx-failclosed-*`) hard-rejects any gpu_generation
     * outside {13, 14} as AGX_CHIP_UNKNOWN and fails device init before
     * GET_PARAMS' *other* fields are ever consulted -- with 0 here, the
     * honeykrisp-ICD-over-this-shim smoke test (gpu/stage-win-arm64-shim)
     * could never get past `agx_open_device()`, so
     * vkEnumeratePhysicalDevices would report zero devices, same as today
     * without this shim at all. 13 is the *minimum* change that clears
     * that gate -- picked, not 14, because num_clusters_total=1 below then
     * resolves to AGX_CHIP_G13G specifically, which is this shim's own
     * documented H2 milestone target (README.md "How this backs the ICD
     * on the M1", the ntagx-shim file header, and
     * drivers/AppleAgxGpu/README.md's H2 milestone all already name
     * "G13G" as the expected fake-enumeration result -- this was the
     * anticipated adjustment, not a new decision). This is a real,
     * public Apple GPU *architecture family* number the honeykrisp
     * command-stream encoder branches on (VERIFIED agx_chip.c's switch has
     * no other reachable case) -- not a measured T8103/G13 hardware fact;
     * every other field below stays an obviously-fake sentinel specifically
     * so nothing about this GET_PARAMS block is ever mistaken for real
     * silicon telemetry: chip_id is still 0xFEEDFACE (never a real Apple
     * chip ID), gpu_revision is still the BCD-invalid 0xFF, gpu_variant is
     * still '?' (not G/S/C/D), max_frequency_khz is still 1. A real T8103
     * reports gpu_generation=13 too -- that one field is unavoidably
     * shared between "the only value that satisfies this consumer's gate"
     * and "part of what real hardware also reports" precisely because it
     * denotes an architecture family, not a per-unit fact; nothing here
     * fabricates a chip_id, revision, or die/cluster/core count to match
     * any real M1/T8103 SKU. */
    out->features = 0;
    out->gpu_generation = 13;
    out->gpu_variant = (uint32_t)'?';
    out->gpu_revision = 0xFFu;
    out->chip_id = 0xFEEDFACEu;
    out->num_dies = 1;
    out->num_clusters_total = 1;
    out->num_cores_per_cluster = 1;
    out->max_frequency_khz = 1;
    for (i = 0; i < NTASI_KMD_UAPI_MAX_CLUSTERS; i++)
        out->core_masks[i] = (i == 0) ? 1u : 0u;
    out->vm_start = 0x1000000000ULL;
    out->vm_end = 0x2000000000ULL;
    out->vm_kernel_min_size = 0;
    out->max_commands_per_submission = 64;
    out->max_attachments = 16;
    out->command_timestamp_frequency_hz = 1;
}

static int handle_get_params(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_get_params *p = (struct ntasi_kmd_uapi_get_params *)arg;
    struct ntasi_kmd_uapi_params_global fake;
    size_t n;

    (void)dev;

    if (p->param_group != 0 || p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->pointer == 0 || p->size == 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    ntagx_shim_fake_params(&fake);

    /* GET_PARAMS size-clamping contract (asahi_drm.h:230-236, VERIFIED per
     * kmd-uapi-core's own README): copy min(caller size, our struct size)
     * bytes, so forward-compat (a caller built against an older/smaller
     * params_global) still gets a valid prefix. */
    n = (size_t)p->size;
    if (n > sizeof(fake))
        n = sizeof(fake);

    memcpy((void *)(uintptr_t)p->pointer, &fake, n);
    return NTAGX_SHIM_OK;
}

/* --- VM_CREATE / VM_DESTROY ---------------------------------------------- */

static int handle_vm_create(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_vm_create *p = (struct ntasi_kmd_uapi_vm_create *)arg;
    uint32_t i;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    for (i = 0; i < NTAGX_SHIM_MAX_VMS; i++) {
        if (dev->vms[i].in_use)
            continue;

        dev->vms[i].in_use = true;
        dev->vms[i].kernel_start = p->kernel_start;
        dev->vms[i].kernel_end = p->kernel_end;

        p->vm_id = i + 1;
        return NTAGX_SHIM_OK;
    }
    return NTAGX_SHIM_ERR_NO_SPACE;
}

static int handle_vm_destroy(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_vm_destroy *p = (struct ntasi_kmd_uapi_vm_destroy *)arg;
    struct ntagx_shim_vm *vm;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    vm = find_vm(dev, p->vm_id);
    if (vm == NULL)
        return NTAGX_SHIM_ERR_NOT_FOUND;

    vm->in_use = false;
    return NTAGX_SHIM_OK;
}

/* --- GEM_CREATE / GEM_MMAP_OFFSET / GEM_MMAP / GEM_MUNMAP / GEM_CLOSE ---- */

static int handle_gem_create(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_gem_create *p = (struct ntasi_kmd_uapi_gem_create *)arg;
    uint32_t i;
    void *mem;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->size == 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if ((p->flags & ~(uint32_t)(NTASI_KMD_UAPI_GEM_WRITEBACK | NTASI_KMD_UAPI_GEM_VM_PRIVATE)) != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if ((p->flags & NTASI_KMD_UAPI_GEM_VM_PRIVATE) != 0 && find_vm(dev, p->vm_id) == NULL)
        return NTAGX_SHIM_ERR_NOT_FOUND;

    for (i = 0; i < NTAGX_SHIM_MAX_BOS; i++) {
        if (dev->bos[i].in_use)
            continue;

        /* "allocations are ordinary host memory" (this task's charter) --
         * never GPU memory, there is none. */
        mem = malloc((size_t)p->size);
        if (mem == NULL)
            return NTAGX_SHIM_ERR_OOM;

        dev->bos[i].in_use = true;
        dev->bos[i].size = p->size;
        dev->bos[i].flags = p->flags;
        dev->bos[i].vm_id = p->vm_id;
        dev->bos[i].host_mem = mem;
        dev->bos[i].bound = false;
        dev->bos[i].bind_vm_id = 0;
        dev->bos[i].bind_addr = 0;
        dev->bos[i].mapped = false;

        p->handle = i + 1;
        return NTAGX_SHIM_OK;
    }
    return NTAGX_SHIM_ERR_NO_SPACE;
}

static int handle_gem_mmap_offset(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_gem_mmap_offset *p = (struct ntasi_kmd_uapi_gem_mmap_offset *)arg;
    struct ntagx_shim_bo *bo;

    if (p->flags != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    bo = find_bo(dev, p->handle);
    if (bo == NULL)
        return NTAGX_SHIM_ERR_NOT_FOUND;

    /* FAKE: a synthesized, never-cached token -- there is no real mmap(2)
     * to hand it to (see ntagx_shim.h SIMPLIFICATIONS). */
    dev->next_mmap_offset_token += 0x1000u;
    p->offset = dev->next_mmap_offset_token;
    return NTAGX_SHIM_OK;
}

static int handle_gem_mmap(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_gem_mmap *p = (struct ntasi_kmd_uapi_gem_mmap *)arg;
    struct ntagx_shim_bo *bo;

    if (p->flags != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    bo = find_bo(dev, p->handle);
    if (bo == NULL)
        return NTAGX_SHIM_ERR_NOT_FOUND;

    /* FAKE: fixed_va is accepted but never honored -- this shim has no
     * MMU/VA control, so it always returns the BO's real host allocation
     * address regardless of what the caller asked to be placed at. A real
     * KMD must honor a nonzero fixed_va (agx_bo_map_placed depends on it,
     * per honeykrisp-h1-execution.md's `bo_mmap` row). */
    p->user_va = (uint64_t)(uintptr_t)bo->host_mem;
    bo->mapped = true;
    return NTAGX_SHIM_OK;
}

static int handle_gem_munmap(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_gem_munmap *p = (struct ntasi_kmd_uapi_gem_munmap *)arg;
    struct ntagx_shim_bo *bo;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    bo = find_bo(dev, p->handle);
    if (bo == NULL)
        return NTAGX_SHIM_ERR_NOT_FOUND;

    bo->mapped = false;
    return NTAGX_SHIM_OK;
}

static int handle_gem_close(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_gem_close *p = (struct ntasi_kmd_uapi_gem_close *)arg;
    struct ntagx_shim_bo *bo;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    bo = find_bo(dev, p->handle);
    if (bo == NULL)
        return NTAGX_SHIM_ERR_NOT_FOUND;

    free(bo->host_mem);
    bo->host_mem = NULL;
    bo->in_use = false;
    bo->mapped = false;
    return NTAGX_SHIM_OK;
}

/* --- VM_BIND ("GEM_BIND" in this task's shorthand -- kmd-uapi-core has no
 * separate GEM_BIND ioctl; VM_BIND is the ioctl, see kmd_uapi.h:318-320) -- */

static int handle_vm_bind(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_vm_bind *p = (struct ntasi_kmd_uapi_vm_bind *)arg;
    const uint8_t *base;
    uint32_t i;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (find_vm(dev, p->vm_id) == NULL)
        return NTAGX_SHIM_ERR_NOT_FOUND;
    if (p->num_binds == 0)
        return NTAGX_SHIM_OK;
    if (p->num_binds > NTAGX_SHIM_MAX_BIND_OPS_PER_CALL)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->stride < (uint32_t)sizeof(struct ntasi_kmd_uapi_gem_bind_op))
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->userptr == 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    base = (const uint8_t *)(uintptr_t)p->userptr;

    /* Pass 1: validate the whole batch before applying any of it -- matches
     * a real kernel's all-or-nothing VM_BIND behavior; no partial binds are
     * ever left behind by a rejected call. */
    for (i = 0; i < p->num_binds; i++) {
        const struct ntasi_kmd_uapi_gem_bind_op *op =
            (const struct ntasi_kmd_uapi_gem_bind_op *)(const void *)(base + (size_t)i * p->stride);

        if ((op->flags & ~(uint32_t)(NTASI_KMD_UAPI_BIND_UNBIND | NTASI_KMD_UAPI_BIND_READ |
                                      NTASI_KMD_UAPI_BIND_WRITE | NTASI_KMD_UAPI_BIND_SINGLE_PAGE)) != 0)
            return NTAGX_SHIM_ERR_BAD_ARG;

        /* "handle: GEM object to bind (unused for UNBIND)" (kmd_uapi.h:306) */
        if ((op->flags & NTASI_KMD_UAPI_BIND_UNBIND) == 0 && find_bo(dev, op->handle) == NULL)
            return NTAGX_SHIM_ERR_NOT_FOUND;
    }

    /* Pass 2: apply. OUR DESIGN bookkeeping only -- records the most recent
     * successful bind per BO, no real range tracking or MMU behind it. */
    for (i = 0; i < p->num_binds; i++) {
        const struct ntasi_kmd_uapi_gem_bind_op *op =
            (const struct ntasi_kmd_uapi_gem_bind_op *)(const void *)(base + (size_t)i * p->stride);

        if ((op->flags & NTASI_KMD_UAPI_BIND_UNBIND) == 0) {
            struct ntagx_shim_bo *bo = find_bo(dev, op->handle);

            if (bo != NULL) {
                bo->bound = true;
                bo->bind_vm_id = p->vm_id;
                bo->bind_addr = op->addr;
            }
        }
    }

    return NTAGX_SHIM_OK;
}

/* --- QUEUE_CREATE / QUEUE_DESTROY ----------------------------------------- */

static int handle_queue_create(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_queue_create *p = (struct ntasi_kmd_uapi_queue_create *)arg;
    uint32_t i;

    if (p->flags != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->priority > (uint32_t)NTASI_KMD_UAPI_PRIORITY_REALTIME)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (find_vm(dev, p->vm_id) == NULL)
        return NTAGX_SHIM_ERR_NOT_FOUND;

    for (i = 0; i < NTAGX_SHIM_MAX_QUEUES; i++) {
        if (dev->queues[i].in_use)
            continue;

        dev->queues[i].in_use = true;
        dev->queues[i].vm_id = p->vm_id;
        dev->queues[i].priority = p->priority;
        dev->queues[i].usc_exec_base = p->usc_exec_base;

        p->queue_id = i + 1;
        return NTAGX_SHIM_OK;
    }
    return NTAGX_SHIM_ERR_NO_SPACE;
}

static int handle_queue_destroy(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_queue_destroy *p = (struct ntasi_kmd_uapi_queue_destroy *)arg;
    struct ntagx_shim_queue *q;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    q = find_queue(dev, p->queue_id);
    if (q == NULL)
        return NTAGX_SHIM_ERR_NOT_FOUND;

    q->in_use = false;
    return NTAGX_SHIM_OK;
}

/* --- SUBMIT ---------------------------------------------------------------
 *
 * "Empty" means cmdbuf_size == 0: no render/compute payload at all. Per
 * this task and drivers/AppleAgxGpu/README.md ("empty submits are
 * pure transfer path, no GPU needed -- VERIFIED it's fence-only,
 * hk_queue.c:45-77"), an empty submit resolves every out-fence immediately
 * via kmd-syncobj-core, with no GPU involved at all. A non-empty submit is
 * fully validated but NEVER executed: this shim has no GPU, so it returns
 * NTAGX_SHIM_ERR_NO_GPU rather than pretending to run the command stream.
 * -------------------------------------------------------------------------- */

/* Existence probe for a SUBMIT sync-array handle: point 0 is trivially
 * satisfied for EITHER kind (kmd_syncobj.h "point 0 is always trivially
 * satisfied"), so wait_begin()+cancel() at point 0 can only fail with
 * ERR_NOT_FOUND for a genuinely unknown handle -- it never disagrees with
 * the caller's declared sync_type. Full BINARY-vs-TIMELINE kind agreement
 * is left to surface naturally as ERR_WRONG_KIND (mapped to BAD_ARG) the
 * moment the handle is actually signaled/submitted below. */
static int validate_sync_array(struct ntagx_shim_device *dev, const struct ntasi_kmd_uapi_sync *syncs,
                                uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        struct ntasi_kmd_syncobj_point pt;
        uint32_t waiter_id;
        enum ntasi_kmd_syncobj_wait_result result;
        int rc;

        if (syncs[i].sync_type != NTASI_KMD_UAPI_SYNC_SYNCOBJ &&
            syncs[i].sync_type != NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ)
            return NTAGX_SHIM_ERR_BAD_ARG;
        if (syncs[i].sync_type == NTASI_KMD_UAPI_SYNC_SYNCOBJ && syncs[i].timeline_value != 0)
            return NTAGX_SHIM_ERR_BAD_ARG;

        pt.handle = syncs[i].handle;
        pt.point = 0;
        rc = ntasi_kmd_syncobj_wait_begin(&dev->syncobj, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE,
                                           &waiter_id, &result, NULL);
        if (rc == NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND)
            return NTAGX_SHIM_ERR_NOT_FOUND;
        if (rc != NTASI_KMD_SYNCOBJ_OK)
            return NTAGX_SHIM_ERR_BAD_ARG;
        ntasi_kmd_syncobj_wait_cancel(&dev->syncobj, waiter_id);
    }
    return NTAGX_SHIM_OK;
}

/* Structural walk of the drm_asahi_cmd_header chain (kmd_uapi.h:433-447).
 * Payload bytes following each header are opaque and skipped, exactly
 * matching kmd-uapi-core's own documented scope ("the hardware-register
 * payload bodies are a separate ... seam"). */
static int validate_cmdbuf(const uint8_t *buf, uint32_t size)
{
    uint32_t off = 0;

    while (off < size) {
        struct ntasi_kmd_uapi_cmd_header hdr;

        if (size - off < (uint32_t)sizeof(hdr))
            return NTAGX_SHIM_ERR_BAD_ARG;
        memcpy(&hdr, buf + off, sizeof(hdr));

        if (hdr.cmd_type > (uint16_t)NTASI_KMD_UAPI_SET_COMPUTE_ATTACHMENTS)
            return NTAGX_SHIM_ERR_BAD_ARG;

        off += (uint32_t)sizeof(hdr);
        if (hdr.size > size - off)
            return NTAGX_SHIM_ERR_BAD_ARG;
        off += hdr.size;
    }
    return NTAGX_SHIM_OK;
}

static int handle_submit(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_submit *p = (struct ntasi_kmd_uapi_submit *)arg;
    const struct ntasi_kmd_uapi_sync *syncs;
    const struct ntasi_kmd_uapi_sync *out_syncs;
    uint64_t total_syncs;
    uint32_t i;
    int rc;

    if (p->flags != 0 || p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (find_queue(dev, p->queue_id) == NULL)
        return NTAGX_SHIM_ERR_NOT_FOUND;

    total_syncs = (uint64_t)p->in_sync_count + (uint64_t)p->out_sync_count;
    if (total_syncs > NTAGX_SHIM_MAX_SYNCS_PER_SUBMIT)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (total_syncs > 0 && p->syncs == 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    syncs = (const struct ntasi_kmd_uapi_sync *)(uintptr_t)p->syncs;
    rc = validate_sync_array(dev, syncs, (uint32_t)total_syncs);
    if (rc != NTAGX_SHIM_OK)
        return rc;

    /* Only formed when out_sync_count > 0, which implies total_syncs > 0
     * and therefore syncs != NULL (checked above) -- never a null-based
     * pointer computation. */
    out_syncs = (p->out_sync_count > 0) ? syncs + p->in_sync_count : NULL;

    if (p->cmdbuf_size == 0) {
        /* EMPTY submit: fence-only, GPU-free. Resolve every out-fence NOW,
         * via kmd-syncobj-core, exactly as this task specifies. */
        for (i = 0; i < p->out_sync_count; i++) {
            const struct ntasi_kmd_uapi_sync *s = &out_syncs[i];

            rc = (s->sync_type == NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ)
                     ? ntasi_kmd_syncobj_timeline_signal(&dev->syncobj, s->handle, s->timeline_value)
                     : ntasi_kmd_syncobj_signal(&dev->syncobj, s->handle);
            if (rc != NTASI_KMD_SYNCOBJ_OK)
                return map_syncobj_rc(rc);
        }
        return NTAGX_SHIM_OK;
    }

    /* Non-empty: validate the cmd_header chain structurally (payload bodies
     * stay opaque, out of scope -- see validate_cmdbuf()). */
    if (p->cmdbuf == 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    rc = validate_cmdbuf((const uint8_t *)(uintptr_t)p->cmdbuf, p->cmdbuf_size);
    if (rc != NTAGX_SHIM_OK)
        return rc;

    /* Well-formed, but this is a GPU-free shim. MATERIALIZE (promise, not
     * complete) every TIMELINE out-fence -- a WAIT_FOR_SUBMIT waiter can
     * observe "submitted" -- but never signal it; only an explicit later
     * SYNCOBJ_TIMELINE_SIGNAL call (standing in for a GPU-completion IRQ
     * this shim does not have) can complete it. BINARY out-syncs have no
     * separate materialize step in kmd-syncobj-core (signal() is atomic),
     * so there is nothing to do for them here. */
    for (i = 0; i < p->out_sync_count; i++) {
        const struct ntasi_kmd_uapi_sync *s = &out_syncs[i];

        if (s->sync_type == NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ) {
            rc = ntasi_kmd_syncobj_submit(&dev->syncobj, s->handle, s->timeline_value);
            if (rc != NTASI_KMD_SYNCOBJ_OK)
                return map_syncobj_rc(rc);
        }
    }

    return NTAGX_SHIM_ERR_NO_GPU;
}

/* --- syncobj family: thin wrappers over kmd-syncobj-core ------------------ */

static int handle_syncobj_create(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_syncobj_create *p = (struct ntasi_kmd_uapi_syncobj_create *)arg;
    bool timeline = (p->flags & NTAGX_SHIM_SYNCOBJ_CREATE_TIMELINE) != 0;
    uint32_t real_flags = p->flags & ~(uint32_t)NTAGX_SHIM_SYNCOBJ_CREATE_TIMELINE;
    uint32_t handle;
    int rc;

    if ((real_flags & ~(uint32_t)NTASI_KMD_UAPI_SYNCOBJ_CREATE_SIGNALED) != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    /* NTASI_KMD_UAPI_SYNCOBJ_CREATE_SIGNALED (kmd_uapi.h) and
     * NTASI_KMD_SYNCOBJ_CREATE_SIGNALED (kmd_syncobj.h) are numerically
     * identical (both 1u<<0, mirroring the same real DRM_SYNCOBJ_CREATE_
     * SIGNALED bit) -- real_flags is passed straight through. */
    rc = ntasi_kmd_syncobj_create(&dev->syncobj,
                                   timeline ? NTASI_KMD_SYNCOBJ_TIMELINE : NTASI_KMD_SYNCOBJ_BINARY,
                                   real_flags, &handle);
    if (rc != NTASI_KMD_SYNCOBJ_OK)
        return map_syncobj_rc(rc);

    p->handle = handle;
    return NTAGX_SHIM_OK;
}

static int handle_syncobj_destroy(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_syncobj_destroy *p = (struct ntasi_kmd_uapi_syncobj_destroy *)arg;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    return map_syncobj_rc(ntasi_kmd_syncobj_destroy(&dev->syncobj, p->handle));
}

/* Shared by SYNCOBJ_SIGNAL and SYNCOBJ_RESET (identical struct shape,
 * kmd_uapi.h:666-677). First-error-stops (OUR DESIGN simplification,
 * documented in README.md), not atomic-all-or-nothing. */
static int handle_syncobj_array(struct ntagx_shim_device *dev, void *arg, bool is_signal)
{
    struct ntasi_kmd_uapi_syncobj_array *p = (struct ntasi_kmd_uapi_syncobj_array *)arg;
    const uint32_t *handles;
    uint32_t i;
    int rc;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->count_handles == 0 || p->handles == 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->count_handles > NTAGX_SHIM_MAX_SYNCS_PER_SUBMIT)
        return NTAGX_SHIM_ERR_BAD_ARG;

    handles = (const uint32_t *)(uintptr_t)p->handles;

    for (i = 0; i < p->count_handles; i++) {
        rc = is_signal ? ntasi_kmd_syncobj_signal(&dev->syncobj, handles[i])
                        : ntasi_kmd_syncobj_reset(&dev->syncobj, handles[i]);
        if (rc != NTASI_KMD_SYNCOBJ_OK)
            return map_syncobj_rc(rc);
    }
    return NTAGX_SHIM_OK;
}

/* Shared by SYNCOBJ_TIMELINE_SIGNAL and SYNCOBJ_QUERY (identical struct
 * shape, kmd_uapi.h:727-741). `points` is IN for TIMELINE_SIGNAL, OUT for
 * QUERY. First-error-stops, same simplification as handle_syncobj_array(). */
static int handle_syncobj_timeline_array(struct ntagx_shim_device *dev, void *arg, bool is_query)
{
    struct ntasi_kmd_uapi_syncobj_timeline_array *p = (struct ntasi_kmd_uapi_syncobj_timeline_array *)arg;
    const uint32_t *handles;
    uint64_t *points;
    uint32_t i;
    int rc;

    if (p->count_handles == 0 || p->handles == 0 || p->points == 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->count_handles > NTAGX_SHIM_MAX_SYNCS_PER_SUBMIT)
        return NTAGX_SHIM_ERR_BAD_ARG;

    handles = (const uint32_t *)(uintptr_t)p->handles;
    points = (uint64_t *)(uintptr_t)p->points;

    if (is_query) {
        /* Flag bit values are numerically identical by construction (both
         * mirror DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED = 1u<<0). */
        if ((p->flags & ~(uint32_t)NTASI_KMD_UAPI_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0)
            return NTAGX_SHIM_ERR_BAD_ARG;

        for (i = 0; i < p->count_handles; i++) {
            rc = ntasi_kmd_syncobj_query(&dev->syncobj, handles[i], p->flags, &points[i]);
            if (rc != NTASI_KMD_SYNCOBJ_OK)
                return map_syncobj_rc(rc);
        }
    } else {
        if (p->flags != 0) /* TIMELINE_SIGNAL: flags MBZ, kmd_uapi.h:735 */
            return NTAGX_SHIM_ERR_BAD_ARG;

        for (i = 0; i < p->count_handles; i++) {
            rc = ntasi_kmd_syncobj_timeline_signal(&dev->syncobj, handles[i], points[i]);
            if (rc != NTASI_KMD_SYNCOBJ_OK)
                return map_syncobj_rc(rc);
        }
    }
    return NTAGX_SHIM_OK;
}

static int handle_syncobj_transfer(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_syncobj_transfer *p = (struct ntasi_kmd_uapi_syncobj_transfer *)arg;

    if (p->pad != 0 || p->flags != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    return map_syncobj_rc(ntasi_kmd_syncobj_transfer(&dev->syncobj, p->dst_handle, p->dst_point,
                                                       p->src_handle, p->src_point, p->flags));
}

/* Common flag mask kmd-syncobj-core actually models; WAIT_AVAILABLE/
 * WAIT_DEADLINE are real-wallclock-only features it intentionally does not
 * model (kmd_syncobj.h:178-180) -- accepted-and-ignored here (masked out
 * before forwarding), not rejected, matching a driver that treats them as
 * hints it is free to ignore in a non-realtime model. */
#define NTAGX_SHIM_WAIT_FLAGS_KNOWN \
    (NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | \
     NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE | NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE)

static int handle_syncobj_wait(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_syncobj_wait *p = (struct ntasi_kmd_uapi_syncobj_wait *)arg;
    const uint32_t *handles;
    struct ntasi_kmd_syncobj_point points[NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS];
    uint32_t i, waiter_id, first_index = 0, shim_flags;
    enum ntasi_kmd_syncobj_wait_result result;
    int rc;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->count_handles == 0 || p->count_handles > NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->handles == 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if ((p->flags & ~(uint32_t)NTAGX_SHIM_WAIT_FLAGS_KNOWN) != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    handles = (const uint32_t *)(uintptr_t)p->handles;
    for (i = 0; i < p->count_handles; i++) {
        points[i].handle = handles[i];
        points[i].point = 0; /* SYNCOBJ_WAIT is the BINARY-shaped variant */
    }

    shim_flags = p->flags & (uint32_t)(NTASI_KMD_SYNCOBJ_WAIT_ALL | NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT);

    rc = ntasi_kmd_syncobj_wait_begin(&dev->syncobj, points, p->count_handles, shim_flags,
                                       map_timeout_to_deadline_tick(p->timeout_nsec), &waiter_id, &result,
                                       &first_index);
    if (rc != NTASI_KMD_SYNCOBJ_OK)
        return map_syncobj_rc(rc);

    /* One-shot: this ioctl call is the whole wait, so the waiter is not
     * kept registered past it (see file header "WAIT/TIMELINE_WAIT NEVER
     * BLOCK"). */
    ntasi_kmd_syncobj_wait_cancel(&dev->syncobj, waiter_id);

    p->first_signaled = first_index;
    return wait_result_to_status(result);
}

static int handle_syncobj_timeline_wait(struct ntagx_shim_device *dev, void *arg)
{
    struct ntasi_kmd_uapi_syncobj_timeline_wait *p = (struct ntasi_kmd_uapi_syncobj_timeline_wait *)arg;
    const uint32_t *handles;
    const uint64_t *in_points;
    struct ntasi_kmd_syncobj_point points[NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS];
    uint32_t i, waiter_id, first_index = 0, shim_flags;
    enum ntasi_kmd_syncobj_wait_result result;
    int rc;

    if (p->pad != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->count_handles == 0 || p->count_handles > NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if (p->handles == 0 || p->points == 0)
        return NTAGX_SHIM_ERR_BAD_ARG;
    if ((p->flags & ~(uint32_t)NTAGX_SHIM_WAIT_FLAGS_KNOWN) != 0)
        return NTAGX_SHIM_ERR_BAD_ARG;

    handles = (const uint32_t *)(uintptr_t)p->handles;
    in_points = (const uint64_t *)(uintptr_t)p->points;
    for (i = 0; i < p->count_handles; i++) {
        points[i].handle = handles[i];
        points[i].point = in_points[i];
    }

    shim_flags = p->flags & (uint32_t)(NTASI_KMD_SYNCOBJ_WAIT_ALL | NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT);

    rc = ntasi_kmd_syncobj_wait_begin(&dev->syncobj, points, p->count_handles, shim_flags,
                                       map_timeout_to_deadline_tick(p->timeout_nsec), &waiter_id, &result,
                                       &first_index);
    if (rc != NTASI_KMD_SYNCOBJ_OK)
        return map_syncobj_rc(rc);

    ntasi_kmd_syncobj_wait_cancel(&dev->syncobj, waiter_id);

    p->first_signaled = first_index;
    return wait_result_to_status(result);
}

/* --- public API: open / close / ioctl dispatch ---------------------------- */

int ntagx_shim_open(struct ntagx_shim_device *dev, ntagx_shim_handle_t *out_handle)
{
    if (dev == NULL || out_handle == NULL)
        return NTAGX_SHIM_ERR_BAD_HANDLE;

    memset(dev, 0, sizeof(*dev));
    ntasi_kmd_syncobj_store_init(&dev->syncobj);
    dev->next_mmap_offset_token = 0x1000;
    dev->open = true;

    *out_handle = dev;
    return NTAGX_SHIM_OK;
}

void ntagx_shim_close(ntagx_shim_handle_t handle)
{
    struct ntagx_shim_device *dev = handle;
    uint32_t i;

    if (dev == NULL || !dev->open)
        return;

    for (i = 0; i < NTAGX_SHIM_MAX_BOS; i++) {
        if (dev->bos[i].in_use && dev->bos[i].host_mem != NULL) {
            free(dev->bos[i].host_mem);
            dev->bos[i].host_mem = NULL;
        }
        dev->bos[i].in_use = false;
    }
    dev->open = false;
}

struct ntasi_kmd_syncobj_store *ntagx_shim_syncobj_store(ntagx_shim_handle_t handle)
{
    struct ntagx_shim_device *dev = handle;

    if (dev == NULL || !dev->open)
        return NULL;
    return &dev->syncobj;
}

int ntagx_shim_ioctl(ntagx_shim_handle_t handle, uint32_t cmd, void *arg)
{
    struct ntagx_shim_device *dev = handle;
    uint32_t ctl, in_size, out_size;

    if (dev == NULL || !dev->open)
        return NTAGX_SHIM_ERR_BAD_HANDLE;

    /* Validate `cmd` against kmd-uapi-core's own dispatch table -- the SAME
     * table a real `agx_device_win.c` ntagx_ioctl() consults to compute a
     * Windows CTL_CODE. Here it only confirms `cmd` is one of the 23 pinned
     * literals; ctl/in_size/out_size are meaningful for a real
     * DeviceIoControl transport and unused for an in-process shim call
     * (see ntagx_shim.h "INTEGRATION SHAPE"). */
    if (ntasi_kmd_uapi_cmd_to_ctl(cmd, &ctl, &in_size, &out_size) != 0)
        return NTAGX_SHIM_ERR_BAD_CMD;
    (void)ctl;
    (void)in_size;
    (void)out_size;

    if (arg == NULL)
        return NTAGX_SHIM_ERR_BAD_ARG;

    switch (cmd) {
    case NTASI_KMD_UAPI_IOCTL_GET_PARAMS:
        return handle_get_params(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_VM_CREATE:
        return handle_vm_create(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_VM_DESTROY:
        return handle_vm_destroy(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_VM_BIND:
        return handle_vm_bind(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_GEM_CREATE:
        return handle_gem_create(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET:
        return handle_gem_mmap_offset(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE:
        return handle_queue_create(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY:
        return handle_queue_destroy(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_SUBMIT:
        return handle_submit(dev, arg);

    case NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE:
        return handle_syncobj_create(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY:
        return handle_syncobj_destroy(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL:
        return handle_syncobj_array(dev, arg, true);
    case NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET:
        return handle_syncobj_array(dev, arg, false);
    case NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL:
        return handle_syncobj_timeline_array(dev, arg, false);
    case NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY:
        return handle_syncobj_timeline_array(dev, arg, true);
    case NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT:
        return handle_syncobj_wait(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT:
        return handle_syncobj_timeline_wait(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER:
        return handle_syncobj_transfer(dev, arg);

    case NTASI_KMD_UAPI_IOCTL_GEM_CLOSE:
        return handle_gem_close(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_GEM_MMAP:
        return handle_gem_mmap(dev, arg);
    case NTASI_KMD_UAPI_IOCTL_GEM_MUNMAP:
        return handle_gem_munmap(dev, arg);

    case NTASI_KMD_UAPI_IOCTL_GET_TIME:
    case NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT:
        /* Recognized by kmd-uapi-core's cmd table; deliberately NOT
         * implemented by this shim (see ntagx_shim.h file header
         * "SIMPLIFICATIONS" and README.md). */
        return NTAGX_SHIM_ERR_UNKNOWN_IOCTL;

    default:
        /* Unreachable: cmd_to_ctl() above already validated `cmd` against
         * the very same 23-entry table this switch covers case-by-case.
         * Kept as defense in depth; not exercised by any test. */
        return NTAGX_SHIM_ERR_UNKNOWN_IOCTL;
    }
}
