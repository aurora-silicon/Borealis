/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agxkmd_objtable.h"

#include <string.h>

/* See kmd_uapi.h ntasi_kmd_uapi_gem_flags; not included here to keep this
 * file's only dependency on the uapi seam confined to agxkmd_validate.c
 * (which already includes kmd_uapi.h) -- the bit value is stable ABI
 * (asahi_drm.h:285-298, mirrored kmd_uapi.h:262-266) so a local copy that
 * would drift is worse than a documented literal. */
#define AGXKMD_GEM_VM_PRIVATE_BIT (1u << 1)
#define AGXKMD_BIND_UNBIND_BIT (1u << 0)
#define AGXKMD_BIND_READ_BIT (1u << 1)
#define AGXKMD_BIND_WRITE_BIT (1u << 2)
#define AGXKMD_BIND_SINGLE_PAGE_BIT (1u << 3)
#define AGXKMD_BIND_MAP_MASK \
    (AGXKMD_BIND_READ_BIT | AGXKMD_BIND_WRITE_BIT | AGXKMD_BIND_SINGLE_PAGE_BIT)
#define AGXKMD_VM_USER_START 0x4000ull
#define AGXKMD_VM_USER_END 0x7fffff8000ull

void agxkmd_objtable_init(struct agxkmd_objtable *t)
{
    memset(t, 0, sizeof(*t));
}

/* ------------------------------------------------------------------- VM */

int agxkmd_vm_create(struct agxkmd_objtable *t, uint64_t kernel_start, uint64_t kernel_end,
                      uint32_t *out_vm_id)
{
    if (t == NULL || out_vm_id == NULL)
        return AGXKMD_ERR_ARGUMENT;
    if (kernel_start >= kernel_end)
        return AGXKMD_ERR_ARGUMENT;
    if ((kernel_start % NTASI_AGX_UAT_PAGE_SIZE) != 0 ||
        (kernel_end % NTASI_AGX_UAT_PAGE_SIZE) != 0)
        return AGXKMD_ERR_ARGUMENT;

    for (uint32_t i = 0; i < AGXKMD_MAX_VMS; i++) {
        if (t->vms[i].in_use)
            continue;
        t->vms[i].in_use = true;
        t->vms[i].vm_id = i + 1u;
        t->vms[i].kernel_start = kernel_start;
        t->vms[i].kernel_end = kernel_end;
        t->vms[i].bo_count = 0;
        t->vms[i].queue_count = 0;
        t->vms[i].binding_count = 0;
        *out_vm_id = t->vms[i].vm_id;
        return AGXKMD_OK;
    }
    return AGXKMD_ERR_NO_SPACE;
}

int agxkmd_vm_destroy(struct agxkmd_objtable *t, uint32_t vm_id)
{
    if (t == NULL || vm_id == 0 || vm_id > AGXKMD_MAX_VMS)
        return AGXKMD_ERR_ARGUMENT;

    struct agxkmd_vm *vm = &t->vms[vm_id - 1u];
    if (!vm->in_use)
        return AGXKMD_ERR_NOT_FOUND;
    if (vm->bo_count != 0 || vm->queue_count != 0 || vm->binding_count != 0)
        return AGXKMD_ERR_BUSY;

    memset(vm, 0, sizeof(*vm));
    return AGXKMD_OK;
}

int agxkmd_vm_lookup(const struct agxkmd_objtable *t, uint32_t vm_id, struct agxkmd_vm *out)
{
    if (t == NULL || out == NULL || vm_id == 0 || vm_id > AGXKMD_MAX_VMS)
        return AGXKMD_ERR_ARGUMENT;

    const struct agxkmd_vm *vm = &t->vms[vm_id - 1u];
    if (!vm->in_use)
        return AGXKMD_ERR_NOT_FOUND;

    *out = *vm;
    return AGXKMD_OK;
}

/* ------------------------------------------------------------------- BO */

int agxkmd_bo_create(struct agxkmd_objtable *t, uint64_t size, uint32_t flags, uint32_t vm_id,
                      uint32_t *out_handle)
{
    if (t == NULL || out_handle == NULL || size == 0)
        return AGXKMD_ERR_ARGUMENT;

    bool vm_private = (flags & AGXKMD_GEM_VM_PRIVATE_BIT) != 0;
    struct agxkmd_vm *owner = NULL;

    if (vm_private) {
        if (vm_id == 0 || vm_id > AGXKMD_MAX_VMS)
            return AGXKMD_ERR_NOT_FOUND;
        owner = &t->vms[vm_id - 1u];
        if (!owner->in_use)
            return AGXKMD_ERR_NOT_FOUND;
    }

    for (uint32_t i = 0; i < AGXKMD_MAX_BOS; i++) {
        if (t->bos[i].in_use)
            continue;
        t->bos[i].in_use = true;
        t->bos[i].handle = i + 1u;
        t->bos[i].size = size;
        t->bos[i].flags = flags;
        t->bos[i].vm_id = vm_private ? vm_id : 0u;
        t->bos[i].mapped = false;
        t->bos[i].binding_count = 0;
        if (owner != NULL)
            owner->bo_count++;
        *out_handle = t->bos[i].handle;
        return AGXKMD_OK;
    }
    return AGXKMD_ERR_NO_SPACE;
}

int agxkmd_bo_close(struct agxkmd_objtable *t, uint32_t handle)
{
    if (t == NULL || handle == 0 || handle > AGXKMD_MAX_BOS)
        return AGXKMD_ERR_ARGUMENT;

    struct agxkmd_bo *bo = &t->bos[handle - 1u];
    if (!bo->in_use)
        return AGXKMD_ERR_NOT_FOUND;
    if (bo->binding_count != 0)
        return AGXKMD_ERR_BUSY;

    if (bo->vm_id != 0 && bo->vm_id <= AGXKMD_MAX_VMS) {
        struct agxkmd_vm *owner = &t->vms[bo->vm_id - 1u];
        if (owner->in_use && owner->bo_count > 0)
            owner->bo_count--;
    }

    memset(bo, 0, sizeof(*bo));
    return AGXKMD_OK;
}

int agxkmd_bo_lookup(const struct agxkmd_objtable *t, uint32_t handle, struct agxkmd_bo *out)
{
    if (t == NULL || out == NULL || handle == 0 || handle > AGXKMD_MAX_BOS)
        return AGXKMD_ERR_ARGUMENT;

    const struct agxkmd_bo *bo = &t->bos[handle - 1u];
    if (!bo->in_use)
        return AGXKMD_ERR_NOT_FOUND;

    *out = *bo;
    return AGXKMD_OK;
}

int agxkmd_bo_set_mapped(struct agxkmd_objtable *t, uint32_t handle, bool mapped)
{
    if (t == NULL || handle == 0 || handle > AGXKMD_MAX_BOS)
        return AGXKMD_ERR_ARGUMENT;

    struct agxkmd_bo *bo = &t->bos[handle - 1u];
    if (!bo->in_use)
        return AGXKMD_ERR_NOT_FOUND;

    bo->mapped = mapped;
    return AGXKMD_OK;
}

/* ---------------------------------------------------------- GPU bindings */

static bool agxkmd_u64_add_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
    *out = a + b;
    return *out < a;
}

static bool agxkmd_ranges_overlap(uint64_t a_start, uint64_t a_end,
                                  uint64_t b_start, uint64_t b_end)
{
    return a_start < b_end && b_start < a_end;
}

static void agxkmd_binding_remove(struct agxkmd_objtable *t,
                                  struct agxkmd_binding *binding)
{
    struct agxkmd_vm *vm = &t->vms[binding->vm_id - 1u];
    struct agxkmd_bo *bo = &t->bos[binding->bo_handle - 1u];

    if (vm->binding_count > 0)
        vm->binding_count--;
    if (bo->binding_count > 0)
        bo->binding_count--;
    memset(binding, 0, sizeof(*binding));
}

int agxkmd_binding_map(struct agxkmd_objtable *t, uint32_t vm_id, uint32_t bo_handle,
                       uint64_t offset, uint64_t range, uint64_t addr, uint32_t flags)
{
    uint64_t end;
    uint64_t accessed;
    uint64_t end_off;
    uint64_t rounded_bo_size;
    struct agxkmd_vm *vm;
    struct agxkmd_bo *bo;
    struct agxkmd_binding *free_slot = NULL;

    if (t == NULL || vm_id == 0 || vm_id > AGXKMD_MAX_VMS ||
        bo_handle == 0 || bo_handle > AGXKMD_MAX_BOS || range == 0)
        return AGXKMD_ERR_ARGUMENT;
    if ((addr | range | offset) & (NTASI_AGX_UAT_PAGE_SIZE - 1u))
        return AGXKMD_ERR_ARGUMENT;
    if ((flags & ~AGXKMD_BIND_MAP_MASK) != 0 ||
        (flags & (AGXKMD_BIND_READ_BIT | AGXKMD_BIND_WRITE_BIT)) == 0 ||
        (flags & AGXKMD_BIND_UNBIND_BIT) != 0)
        return AGXKMD_ERR_ARGUMENT;
    if (agxkmd_u64_add_overflow(addr, range, &end) ||
        addr < AGXKMD_VM_USER_START || end > AGXKMD_VM_USER_END)
        return AGXKMD_ERR_ARGUMENT;

    vm = &t->vms[vm_id - 1u];
    bo = &t->bos[bo_handle - 1u];
    if (!vm->in_use || !bo->in_use)
        return AGXKMD_ERR_NOT_FOUND;
    if (bo->vm_id != 0 && bo->vm_id != vm_id)
        return AGXKMD_ERR_ARGUMENT;
    if (agxkmd_ranges_overlap(addr, end, vm->kernel_start, vm->kernel_end))
        return AGXKMD_ERR_ARGUMENT;

    accessed = (flags & AGXKMD_BIND_SINGLE_PAGE_BIT) != 0
                   ? NTASI_AGX_UAT_PAGE_SIZE
                   : range;
    if (agxkmd_u64_add_overflow(offset, accessed, &end_off) ||
        bo->size > UINT64_MAX - (NTASI_AGX_UAT_PAGE_SIZE - 1u))
        return AGXKMD_ERR_ARGUMENT;
    rounded_bo_size = (bo->size + (NTASI_AGX_UAT_PAGE_SIZE - 1u)) &
                      ~((uint64_t)NTASI_AGX_UAT_PAGE_SIZE - 1u);
    if (end_off > rounded_bo_size)
        return AGXKMD_ERR_ARGUMENT;

    for (uint32_t i = 0; i < AGXKMD_MAX_BINDINGS; i++) {
        struct agxkmd_binding *binding = &t->bindings[i];
        if (!binding->in_use) {
            if (free_slot == NULL)
                free_slot = binding;
            continue;
        }
        if (binding->vm_id == vm_id &&
            agxkmd_ranges_overlap(addr, end, binding->addr,
                                  binding->addr + binding->range)) {
            /* Idempotent re-bind.  Honeykrisp's Win32 WSI present path can
             * re-assert an identical mapping for the same BO at the same
             * address/offset/range/protection -- observed as the read-only
             * "RO shadow" bind (Mesa hk_AllocateMemory: agx_bo_bind at
             * agx_rw_addr_to_ro(va->addr) with BIND_READ) firing twice for
             * one swapchain image BO.  Re-mapping the same pages with the
             * same protection is a no-op: the UAT PTEs are already correct
             * and no new binding record is needed.  The Linux Asahi KMD
             * never sees this pattern (its WSI scanout path exports the BO
             * as a DMA-BUF instead of re-binding), so this permissiveness is
             * specific to the Windows port.  A genuine clash -- same VA,
             * different BO/offset/range/prot -- still falls through to
             * CONFLICT below. */
            if (binding->bo_handle == bo_handle &&
                binding->addr == addr &&
                binding->offset == offset &&
                binding->range == range &&
                binding->flags == flags)
                return AGXKMD_OK;
            return AGXKMD_ERR_CONFLICT;
        }
    }
    if (free_slot == NULL)
        return AGXKMD_ERR_NO_SPACE;

    free_slot->in_use = true;
    free_slot->vm_id = vm_id;
    free_slot->bo_handle = bo_handle;
    free_slot->flags = flags;
    free_slot->offset = offset;
    free_slot->range = range;
    free_slot->addr = addr;
    vm->binding_count++;
    bo->binding_count++;
    return AGXKMD_OK;
}

int agxkmd_binding_unmap(struct agxkmd_objtable *t, uint32_t vm_id, uint64_t addr,
                         uint64_t range)
{
    uint64_t end;
    uint32_t splits = 0;
    uint32_t free_slots = 0;
    struct agxkmd_vm *vm;

    if (t == NULL || vm_id == 0 || vm_id > AGXKMD_MAX_VMS || range == 0)
        return AGXKMD_ERR_ARGUMENT;
    if ((addr | range) & (NTASI_AGX_UAT_PAGE_SIZE - 1u))
        return AGXKMD_ERR_ARGUMENT;
    if (agxkmd_u64_add_overflow(addr, range, &end) ||
        addr < AGXKMD_VM_USER_START || end > AGXKMD_VM_USER_END)
        return AGXKMD_ERR_ARGUMENT;
    vm = &t->vms[vm_id - 1u];
    if (!vm->in_use)
        return AGXKMD_ERR_NOT_FOUND;
    if (agxkmd_ranges_overlap(addr, end, vm->kernel_start, vm->kernel_end))
        return AGXKMD_ERR_ARGUMENT;

    /* Preflight split capacity so an unmap either completes or changes
     * nothing.  Removing a strict middle section creates one extra record. */
    for (uint32_t i = 0; i < AGXKMD_MAX_BINDINGS; i++) {
        struct agxkmd_binding *binding = &t->bindings[i];
        uint64_t bind_end;
        if (!binding->in_use) {
            free_slots++;
            continue;
        }
        if (binding->vm_id != vm_id)
            continue;
        bind_end = binding->addr + binding->range;
        if (binding->addr < addr && bind_end > end)
            splits++;
    }
    if (splits > free_slots)
        return AGXKMD_ERR_NO_SPACE;

    for (uint32_t i = 0; i < AGXKMD_MAX_BINDINGS; i++) {
        struct agxkmd_binding *binding = &t->bindings[i];
        uint64_t bind_start;
        uint64_t bind_end;
        uint64_t cut_start;
        uint64_t cut_end;

        if (!binding->in_use || binding->vm_id != vm_id)
            continue;
        bind_start = binding->addr;
        bind_end = bind_start + binding->range;
        if (!agxkmd_ranges_overlap(addr, end, bind_start, bind_end))
            continue;
        cut_start = addr > bind_start ? addr : bind_start;
        cut_end = end < bind_end ? end : bind_end;

        if (cut_start == bind_start && cut_end == bind_end) {
            agxkmd_binding_remove(t, binding);
        } else if (cut_start == bind_start) {
            uint64_t removed = cut_end - bind_start;
            binding->addr = cut_end;
            binding->range = bind_end - cut_end;
            if ((binding->flags & AGXKMD_BIND_SINGLE_PAGE_BIT) == 0)
                binding->offset += removed;
        } else if (cut_end == bind_end) {
            binding->range = cut_start - bind_start;
        } else {
            struct agxkmd_binding right = *binding;
            struct agxkmd_binding *slot = NULL;
            uint64_t removed_prefix = cut_end - bind_start;
            for (uint32_t j = 0; j < AGXKMD_MAX_BINDINGS; j++) {
                if (!t->bindings[j].in_use) {
                    slot = &t->bindings[j];
                    break;
                }
            }
            /* Capacity was preflighted; this is an internal invariant. */
            if (slot == NULL)
                return AGXKMD_ERR_NO_SPACE;
            binding->range = cut_start - bind_start;
            right.addr = cut_end;
            right.range = bind_end - cut_end;
            if ((right.flags & AGXKMD_BIND_SINGLE_PAGE_BIT) == 0)
                right.offset += removed_prefix;
            *slot = right;
            vm->binding_count++;
            t->bos[right.bo_handle - 1u].binding_count++;
        }
    }
    return AGXKMD_OK;
}

int agxkmd_binding_lookup(const struct agxkmd_objtable *t, uint32_t vm_id, uint64_t addr,
                          struct agxkmd_binding *out)
{
    if (t == NULL || out == NULL || vm_id == 0 || vm_id > AGXKMD_MAX_VMS)
        return AGXKMD_ERR_ARGUMENT;
    if (!t->vms[vm_id - 1u].in_use)
        return AGXKMD_ERR_NOT_FOUND;
    for (uint32_t i = 0; i < AGXKMD_MAX_BINDINGS; i++) {
        const struct agxkmd_binding *binding = &t->bindings[i];
        if (binding->in_use && binding->vm_id == vm_id &&
            addr >= binding->addr && addr < binding->addr + binding->range) {
            *out = *binding;
            return AGXKMD_OK;
        }
    }
    return AGXKMD_ERR_NOT_FOUND;
}

int agxkmd_binding_snapshot_vm(const struct agxkmd_objtable *t, uint32_t vm_id,
                               struct agxkmd_binding *out, uint32_t capacity,
                               uint32_t *out_count)
{
    uint32_t count = 0;

    if (t == NULL || out_count == NULL || vm_id == 0 ||
        vm_id > AGXKMD_MAX_VMS || (out == NULL && capacity != 0))
        return AGXKMD_ERR_ARGUMENT;
    if (!t->vms[vm_id - 1u].in_use)
        return AGXKMD_ERR_NOT_FOUND;
    for (uint32_t i = 0; i < AGXKMD_MAX_BINDINGS; i++)
        if (t->bindings[i].in_use && t->bindings[i].vm_id == vm_id)
            count++;
    *out_count = count;
    if (count > capacity)
        return AGXKMD_ERR_NO_SPACE;
    count = 0;
    for (uint32_t i = 0; i < AGXKMD_MAX_BINDINGS; i++) {
        const struct agxkmd_binding *binding = &t->bindings[i];

        if (binding->in_use && binding->vm_id == vm_id)
            out[count++] = *binding;
    }
    return AGXKMD_OK;
}

int agxkmd_binding_drop_bo(struct agxkmd_objtable *t, uint32_t bo_handle)
{
    if (t == NULL || bo_handle == 0 || bo_handle > AGXKMD_MAX_BOS)
        return AGXKMD_ERR_ARGUMENT;
    if (!t->bos[bo_handle - 1u].in_use)
        return AGXKMD_ERR_NOT_FOUND;
    for (uint32_t i = 0; i < AGXKMD_MAX_BINDINGS; i++) {
        struct agxkmd_binding *binding = &t->bindings[i];
        if (binding->in_use && binding->bo_handle == bo_handle)
            agxkmd_binding_remove(t, binding);
    }
    return AGXKMD_OK;
}

/* ---------------------------------------------------------------- Queue */

int agxkmd_queue_create(struct agxkmd_objtable *t, uint32_t vm_id, uint32_t priority,
                         uint64_t usc_exec_base, uint32_t *out_queue_id)
{
    if (t == NULL || out_queue_id == NULL || priority > 3u)
        return AGXKMD_ERR_ARGUMENT;
    if (vm_id == 0 || vm_id > AGXKMD_MAX_VMS)
        return AGXKMD_ERR_NOT_FOUND;

    struct agxkmd_vm *owner = &t->vms[vm_id - 1u];
    if (!owner->in_use)
        return AGXKMD_ERR_NOT_FOUND;

    for (uint32_t i = 0; i < AGXKMD_MAX_QUEUES; i++) {
        if (t->queues[i].in_use)
            continue;
        t->queues[i].in_use = true;
        t->queues[i].queue_id = i + 1u;
        t->queues[i].vm_id = vm_id;
        t->queues[i].priority = priority;
        t->queues[i].usc_exec_base = usc_exec_base;
        owner->queue_count++;
        *out_queue_id = t->queues[i].queue_id;
        return AGXKMD_OK;
    }
    return AGXKMD_ERR_NO_SPACE;
}

int agxkmd_queue_destroy(struct agxkmd_objtable *t, uint32_t queue_id)
{
    if (t == NULL || queue_id == 0 || queue_id > AGXKMD_MAX_QUEUES)
        return AGXKMD_ERR_ARGUMENT;

    struct agxkmd_queue *q = &t->queues[queue_id - 1u];
    if (!q->in_use)
        return AGXKMD_ERR_NOT_FOUND;

    if (q->vm_id != 0 && q->vm_id <= AGXKMD_MAX_VMS) {
        struct agxkmd_vm *owner = &t->vms[q->vm_id - 1u];
        if (owner->in_use && owner->queue_count > 0)
            owner->queue_count--;
    }

    memset(q, 0, sizeof(*q));
    return AGXKMD_OK;
}

int agxkmd_queue_lookup(const struct agxkmd_objtable *t, uint32_t queue_id,
                         struct agxkmd_queue *out)
{
    if (t == NULL || out == NULL || queue_id == 0 || queue_id > AGXKMD_MAX_QUEUES)
        return AGXKMD_ERR_ARGUMENT;

    const struct agxkmd_queue *q = &t->queues[queue_id - 1u];
    if (!q->in_use)
        return AGXKMD_ERR_NOT_FOUND;

    *out = *q;
    return AGXKMD_OK;
}
