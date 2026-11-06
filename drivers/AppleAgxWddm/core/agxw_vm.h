/* SPDX-License-Identifier: MIT */
#ifndef AGXW_VM_H
#define AGXW_VM_H

/*
 * WDDM device -> AGX UAT context transaction.
 *
 * Context zero belongs to firmware/kernel. Each successful
 * DxgkDdiCreateDevice consumes one of contexts/ASIDs 1..63 and owns a real
 * TTBR0 root supplied by the backend. Identity is published only after that
 * backend succeeds; failure returns the ASID slot to the table.
 *
 * This core is intentionally lock-free. The miniport serializes it because
 * backend callbacks allocate page tables and therefore run at PASSIVE_LEVEL.
 * Dependencies: stddef/stdint only. Host-testable.
 */

#include <stddef.h>
#include <stdint.h>
#include "agxw_profile.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_VM_CONTEXT_COUNT 64u
#define AGXW_VM_MAX_USER_CONTEXTS (AGXW_VM_CONTEXT_COUNT - 1u)
#define AGXW_VM_PAGE_SIZE UINT64_C(0x4000)

/* Measured T6020/G14S params_global values. The upper 512 MiB of the user VA
 * aperture is reserved for the per-VM kernel heaps, exactly as VM_CREATE did. */
#define AGXW_VM_ADDRESS_END UINT64_C(0x7fffff8000)
#define AGXW_VM_KERNEL_SIZE UINT64_C(0x20000000)
#define AGXW_VM_KERNEL_START (AGXW_VM_ADDRESS_END - AGXW_VM_KERNEL_SIZE)

enum agxw_vm_status {
    AGXW_VM_OK = 0,
    AGXW_VM_ERR_ARGUMENT = -1,
    AGXW_VM_ERR_BACKEND_UNAVAILABLE = -2,
    AGXW_VM_ERR_CAPACITY = -3,
    AGXW_VM_ERR_NOT_FOUND = -4,
    AGXW_VM_ERR_BUSY = -5,
    AGXW_VM_ERR_BACKEND = -6,
    AGXW_VM_ERR_STATE = -7
};

enum agxw_vm_slot_state {
    AGXW_VM_SLOT_FREE = 0,
    AGXW_VM_SLOT_CREATING,
    AGXW_VM_SLOT_LIVE,
    AGXW_VM_SLOT_DESTROYING
};

struct agxw_vm_description {
    uint64_t kernel_start;
    uint64_t kernel_end;
    uint64_t runtime_device_cookie;
    uint64_t process_cookie;
    uint32_t pasid;
};

struct agxw_vm_slot {
    struct agxw_vm_description description;
    uint32_t vm_id;
    uint32_t live_references;
    uint8_t state;
};

struct agxw_vm_table {
    struct agxw_vm_slot slots[AGXW_VM_MAX_USER_CONTEXTS];
    uint32_t live_count;
};

typedef int32_t (*agxw_vm_backend_fn)(
    void *context,
    uint32_t vm_id,
    const struct agxw_vm_description *description);

struct agxw_vm_backend {
    void *context;
    agxw_vm_backend_fn create_context;
    agxw_vm_backend_fn destroy_context;
};

void agxw_vm_table_init(struct agxw_vm_table *table);
void agxw_vm_description_init(struct agxw_vm_description *description);
int agxw_vm_description_init_profile(struct agxw_vm_description *description,
                                     const struct agxw_hardware_profile *profile);

int agxw_vm_create_profile(const struct agxw_hardware_profile *profile,
                   struct agxw_vm_table *table,
                   const struct agxw_vm_backend *backend,
                   const struct agxw_vm_description *description,
                   uint32_t *out_vm_id, int32_t *out_backend_status);

int agxw_vm_create(struct agxw_vm_table *table,
                   const struct agxw_vm_backend *backend,
                   const struct agxw_vm_description *description,
                   uint32_t *out_vm_id,
                   int32_t *out_backend_status);

/* Hardware first, identity second. A failed backend destroy keeps the slot
 * live, so a published TTBAT entry can never become an unowned ASID. */
int agxw_vm_destroy(struct agxw_vm_table *table,
                    const struct agxw_vm_backend *backend,
                    uint32_t vm_id,
                    int32_t *out_backend_status);

int agxw_vm_lookup(const struct agxw_vm_table *table,
                   uint32_t vm_id,
                   struct agxw_vm_slot *out_slot);

/* Context/binding paths retain the VM while GPU-visible children exist.
 * Destroy returns BUSY until every retain has a matching release. */
int agxw_vm_retain(struct agxw_vm_table *table, uint32_t vm_id);
int agxw_vm_release(struct agxw_vm_table *table, uint32_t vm_id);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_VM_H */
