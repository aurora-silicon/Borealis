/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXKMD_OBJTABLE_H
#define AGXKMD_OBJTABLE_H

/*
 * agxkmd.sys portable object-table bookkeeping: device -> VM -> BO -> queue,
 * as bounded, no-malloc, no-WDK, host-compilable C11. This is the "object
 * tables" part of the BUILD REALITY split described in
 * gpu/agxkmd/README.md: the driver-side code in ../driver/objtable.c is a
 * thin WDFSPINLOCK-guarded wrapper around exactly these functions, so the
 * bookkeeping logic itself is testable on any host (`make test`) even
 * though the KMDF plumbing around it is not.
 *
 * Object model (README.md "5. Object model"):
 *   AGXKMD device (implicit singleton here; the driver has exactly one WDF
 *   device object per adapter instance)
 *     -> VM (drm_asahi_vm_create; one GPU address space / UAT context 1..63)
 *          -> BO, when created GEM_VM_PRIVATE (vm-scoped GEM object)
 *          -> queue (drm_asahi_queue_create; a CommandQueueInfo + ring)
 *     -> BO, when created without GEM_VM_PRIVATE (vm_id == 0, shared/global)
 *
 * VM id / BO handle / queue id are all 1-based (0 is never a valid id),
 * matching the DRM "handle 0 is invalid" convention this project already
 * follows in kmd-syncobj-core. Each table is a fixed array; the id of an
 * object in slot `i` is always `i + 1`, so lookup is O(1) index arithmetic
 * with an `in_use` guard -- no hash table, no allocation.
 *
 * AGXKMD_MAX_VMS mirrors agx-uat-core's context geometry
 * (NTASI_AGX_UAT_NUM_CONTEXTS == 64, context 0 reserved for the
 * kernel/firmware per drivers/AppleAgxGpu/README.md SS5.2) -- there can
 * never be more than 63 live user VMs because there are only 63 non-kernel
 * UAT context/ASID slots. AGXKMD_MAX_BOS / AGXKMD_MAX_QUEUES are plain
 * skeleton capacity choices (OUR DESIGN; a real driver would size these from
 * a registry/INF parameter or grow dynamically -- fixed arrays are a
 * deliberate simplification for a host-testable skeleton, exactly like this
 * project's other pure-model seams, e.g. kmd-syncobj-core).
 *
 * Pure C11 (stdbool/stdint only). No malloc, no threads, no MMIO/WDK -- see
 * ../driver/objtable.c for the kernel-mode wrapper that adds locking.
 */

#include <stdbool.h>
#include <stdint.h>

#include "../../cores/agx-uat-core/agx_uat.h" /* NTASI_AGX_UAT_NUM_CONTEXTS, NTASI_AGX_UAT_PAGE_SIZE */

/* 63 usable VMs: NTASI_AGX_UAT_NUM_CONTEXTS (64) minus context 0
 * (kernel/firmware), agx-uat-core README / agx-hardware-contract.md SS5.2. */
#define AGXKMD_MAX_VMS ((unsigned)NTASI_AGX_UAT_NUM_CONTEXTS - 1u)
#define AGXKMD_MAX_BOS 4096u    /* OUR DESIGN: skeleton capacity, not an ABI limit */
#define AGXKMD_MAX_QUEUES 256u  /* OUR DESIGN: skeleton capacity, not an ABI limit */
#define AGXKMD_MAX_BINDINGS 8192u /* range records; split unmaps may consume two */

enum agxkmd_status {
    AGXKMD_OK = 0,
    AGXKMD_ERR_ARGUMENT = -1,  /* NULL/out-of-range argument */
    AGXKMD_ERR_NOT_FOUND = -2, /* unknown vm_id/handle/queue_id */
    AGXKMD_ERR_NO_SPACE = -3,  /* table full */
    AGXKMD_ERR_BUSY = -4,      /* e.g. VM_DESTROY while BOs/queues still reference it */
    AGXKMD_ERR_CONFLICT = -5,  /* GPU VA range overlaps an existing mapping */
};

struct agxkmd_vm {
    bool in_use;
    uint32_t vm_id; /* 1-based; == UAT context/ASID slot (1..63) */
    uint64_t kernel_start;
    uint64_t kernel_end;
    uint32_t bo_count;    /* live VM-private BOs bound to this VM */
    uint32_t queue_count; /* live queues bound to this VM */
    uint32_t binding_count; /* live GPU-VA mapping records */
};

struct agxkmd_bo {
    bool in_use;
    uint32_t handle; /* 1-based */
    uint64_t size;
    uint32_t flags;  /* ntasi_kmd_uapi_gem_flags */
    uint32_t vm_id;  /* 0 = shared/global; else the owning VM (GEM_VM_PRIVATE) */
    bool mapped;      /* GEM_MMAP (ext id 21) has assigned this BO a user VA */
    uint32_t binding_count; /* live GPU-VA mapping records referencing this BO */
};

struct agxkmd_binding {
    bool in_use;
    uint32_t vm_id;
    uint32_t bo_handle;
    uint32_t flags; /* READ/WRITE/SINGLE_PAGE; never UNBIND */
    uint64_t offset;
    uint64_t range;
    uint64_t addr;
};

struct agxkmd_queue {
    bool in_use;
    uint32_t queue_id; /* 1-based */
    uint32_t vm_id;
    uint32_t priority;      /* ntasi_kmd_uapi_priority */
    uint64_t usc_exec_base;
};

struct agxkmd_objtable {
    struct agxkmd_vm vms[AGXKMD_MAX_VMS];
    struct agxkmd_bo bos[AGXKMD_MAX_BOS];
    struct agxkmd_queue queues[AGXKMD_MAX_QUEUES];
    struct agxkmd_binding bindings[AGXKMD_MAX_BINDINGS];
};

void agxkmd_objtable_init(struct agxkmd_objtable *t);

/* --- VM (drm_asahi_vm_create/vm_destroy) --- */

/* kernel_start must be < kernel_end and both NTASI_AGX_UAT_PAGE_SIZE-aligned
 * (they become the UAT kernel-VA carve-out this VM must not let user binds
 * touch -- drivers/AppleAgxGpu/README.md SS5.4). */
int agxkmd_vm_create(struct agxkmd_objtable *t, uint64_t kernel_start, uint64_t kernel_end,
                      uint32_t *out_vm_id);

/* AGXKMD_ERR_BUSY if the VM still owns any BO or queue (mirrors a real KMD
 * refusing to tear down a UAT context with live bindings). */
int agxkmd_vm_destroy(struct agxkmd_objtable *t, uint32_t vm_id);

int agxkmd_vm_lookup(const struct agxkmd_objtable *t, uint32_t vm_id, struct agxkmd_vm *out);

/* --- BO / GEM (drm_asahi_gem_create + the ext GEM_CLOSE/MMAP/MUNMAP ids) --- */

/* If `flags` has NTASI_KMD_UAPI_GEM_VM_PRIVATE set, `vm_id` must reference a
 * live VM (AGXKMD_ERR_NOT_FOUND otherwise) and is recorded as the owner
 * (vm->bo_count++); otherwise the BO is shared/global and `vm_id` is stored
 * as 0 regardless of what the caller passed (OUR DESIGN -- the uapi comment
 * for drm_asahi_gem_create::vm_id already says "only meaningful if
 * GEM_VM_PRIVATE set", so ignoring it when unset is the honest reading, not
 * a silent behavior change). */
int agxkmd_bo_create(struct agxkmd_objtable *t, uint64_t size, uint32_t flags, uint32_t vm_id,
                      uint32_t *out_handle);

/* Decrements the owning VM's bo_count (if any) and frees the slot. */
int agxkmd_bo_close(struct agxkmd_objtable *t, uint32_t handle);

int agxkmd_bo_lookup(const struct agxkmd_objtable *t, uint32_t handle, struct agxkmd_bo *out);

/* Records/clears the ext GEM_MMAP (id 21) / GEM_MUNMAP (id 22) mapped state. */
int agxkmd_bo_set_mapped(struct agxkmd_objtable *t, uint32_t handle, bool mapped);

/* --- GPU VA bindings (drm_asahi_vm_bind) ---
 *
 * These mirror the Linux Asahi driver's do_gem_bind()/do_gem_unbind()
 * policy: the full range must lie in the user VA window, must not touch the
 * VM's kernel carve-out, BO access must fit (one page for SINGLE_PAGE), and
 * at least READ or WRITE must be requested.  Map rejects any existing VA
 * overlap.  Unmap accepts holes and splits surviving records as needed.
 */
int agxkmd_binding_map(struct agxkmd_objtable *t, uint32_t vm_id, uint32_t bo_handle,
                       uint64_t offset, uint64_t range, uint64_t addr, uint32_t flags);
int agxkmd_binding_unmap(struct agxkmd_objtable *t, uint32_t vm_id, uint64_t addr,
                         uint64_t range);
int agxkmd_binding_lookup(const struct agxkmd_objtable *t, uint32_t vm_id, uint64_t addr,
                          struct agxkmd_binding *out);
/* out==NULL/capacity==0 performs a count-only query. For a valid live VM,
 * out_count receives the required number of binding records. */
int agxkmd_binding_snapshot_vm(const struct agxkmd_objtable *t, uint32_t vm_id,
                               struct agxkmd_binding *out, uint32_t capacity,
                               uint32_t *out_count);
int agxkmd_binding_drop_bo(struct agxkmd_objtable *t, uint32_t bo_handle);

/* --- Queue (drm_asahi_queue_create/queue_destroy) --- */

/* `vm_id` must reference a live VM. `priority` is not re-validated here
 * (../driver/ioctl_queue.c is expected to call agxkmd_validate_queue_create()
 * first); an out-of-range value is still rejected defensively. */
int agxkmd_queue_create(struct agxkmd_objtable *t, uint32_t vm_id, uint32_t priority,
                         uint64_t usc_exec_base, uint32_t *out_queue_id);

int agxkmd_queue_destroy(struct agxkmd_objtable *t, uint32_t queue_id);

int agxkmd_queue_lookup(const struct agxkmd_objtable *t, uint32_t queue_id,
                         struct agxkmd_queue *out);

#endif /* AGXKMD_OBJTABLE_H */
