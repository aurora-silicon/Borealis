/* SPDX-License-Identifier: MIT */

#include "agxw_vm.h"

static void agxw_vm_zero(void *value, uint32_t size)
{
    unsigned char *bytes = (unsigned char *)value;
    uint32_t i;

    for (i = 0; i < size; i++) {
        bytes[i] = 0;
    }
}

static int agxw_vm_id_valid(uint32_t vm_id)
{
    return vm_id != 0u && vm_id <= AGXW_VM_MAX_USER_CONTEXTS;
}

static int agxw_vm_description_valid(
    const struct agxw_vm_description *description,
    const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile) || description == NULL || description->kernel_start >= description->kernel_end) {
        return 0;
    }
    if ((description->kernel_start & (AGXW_VM_PAGE_SIZE - 1u)) != 0u ||
        (description->kernel_end & (AGXW_VM_PAGE_SIZE - 1u)) != 0u) {
        return 0;
    }
    if (profile->id == AGXW_PROFILE_J813) {
        /* The command reader excludes this exact reservation. Variable M5
         * arenas need per-VM range propagation before they can be admitted. */
        return description->kernel_start == profile->private_start &&
               description->kernel_end == profile->private_end;
    }
    if (description->kernel_end - description->kernel_start <
        AGXW_VM_KERNEL_SIZE) {
        return 0;
    }
    if (description->kernel_end > AGXW_VM_ADDRESS_END) {
        return 0;
    }
    return 1;
}

static int agxw_vm_backend_valid(const struct agxw_vm_backend *backend)
{
    return backend != NULL && backend->context != NULL &&
           backend->create_context != NULL && backend->destroy_context != NULL;
}

void agxw_vm_table_init(struct agxw_vm_table *table)
{
    if (table != NULL) {
        agxw_vm_zero(table, (uint32_t)sizeof(*table));
    }
}

void agxw_vm_description_init(struct agxw_vm_description *description)
{
    (void)agxw_vm_description_init_profile(description, agxw_profile_lookup(AGXW_PROFILE_G14));
}

int agxw_vm_description_init_profile(struct agxw_vm_description *description,
                                     const struct agxw_hardware_profile *profile)
{
    if (description == NULL || !agxw_profile_valid(profile)) {
        return -1;
    }
    agxw_vm_zero(description, (uint32_t)sizeof(*description));
    description->kernel_start = profile->private_start;
    description->kernel_end = profile->private_end;
    return 0;
}

int agxw_vm_create_profile(const struct agxw_hardware_profile *profile,
                   struct agxw_vm_table *table,
                   const struct agxw_vm_backend *backend,
                   const struct agxw_vm_description *description,
                   uint32_t *out_vm_id,
                   int32_t *out_backend_status)
{
    uint32_t i;
    struct agxw_vm_slot *slot = NULL;
    int32_t backend_status;

    if (out_vm_id != NULL) {
        *out_vm_id = 0;
    }
    if (out_backend_status != NULL) {
        *out_backend_status = 0;
    }
    if (table == NULL || description == NULL || out_vm_id == NULL ||
        out_backend_status == NULL || !agxw_vm_description_valid(description, profile)) {
        return AGXW_VM_ERR_ARGUMENT;
    }
    if (!agxw_vm_backend_valid(backend)) {
        return AGXW_VM_ERR_BACKEND_UNAVAILABLE;
    }
    if (table->live_count >= AGXW_VM_MAX_USER_CONTEXTS) {
        return AGXW_VM_ERR_CAPACITY;
    }

    for (i = 0; i < AGXW_VM_MAX_USER_CONTEXTS; i++) {
        if (table->slots[i].state == AGXW_VM_SLOT_FREE) {
            slot = &table->slots[i];
            break;
        }
    }
    if (slot == NULL) {
        return AGXW_VM_ERR_STATE;
    }

    slot->state = AGXW_VM_SLOT_CREATING;
    slot->vm_id = i + 1u;
    slot->description = *description;
    slot->live_references = 0;

    backend_status =
        backend->create_context(backend->context, slot->vm_id, description);
    if (backend_status != 0) {
        *out_backend_status = backend_status;
        agxw_vm_zero(slot, (uint32_t)sizeof(*slot));
        return AGXW_VM_ERR_BACKEND;
    }

    slot->state = AGXW_VM_SLOT_LIVE;
    table->live_count++;
    *out_vm_id = slot->vm_id;
    return AGXW_VM_OK;
}

int agxw_vm_destroy(struct agxw_vm_table *table,
                    const struct agxw_vm_backend *backend,
                    uint32_t vm_id,
                    int32_t *out_backend_status)
{
    struct agxw_vm_slot *slot;
    int32_t backend_status;

    if (out_backend_status != NULL) {
        *out_backend_status = 0;
    }
    if (table == NULL || out_backend_status == NULL || !agxw_vm_id_valid(vm_id)) {
        return AGXW_VM_ERR_ARGUMENT;
    }
    if (!agxw_vm_backend_valid(backend)) {
        return AGXW_VM_ERR_BACKEND_UNAVAILABLE;
    }

    slot = &table->slots[vm_id - 1u];
    if (slot->state == AGXW_VM_SLOT_FREE) {
        return AGXW_VM_ERR_NOT_FOUND;
    }
    if (slot->state != AGXW_VM_SLOT_LIVE || slot->vm_id != vm_id) {
        return AGXW_VM_ERR_STATE;
    }
    if (slot->live_references != 0u) {
        return AGXW_VM_ERR_BUSY;
    }

    slot->state = AGXW_VM_SLOT_DESTROYING;
    backend_status = backend->destroy_context(
        backend->context, vm_id, &slot->description);
    if (backend_status != 0) {
        *out_backend_status = backend_status;
        slot->state = AGXW_VM_SLOT_LIVE;
        return AGXW_VM_ERR_BACKEND;
    }

    agxw_vm_zero(slot, (uint32_t)sizeof(*slot));
    table->live_count--;
    return AGXW_VM_OK;
}

int agxw_vm_lookup(const struct agxw_vm_table *table,
                   uint32_t vm_id,
                   struct agxw_vm_slot *out_slot)
{
    const struct agxw_vm_slot *slot;

    if (table == NULL || out_slot == NULL || !agxw_vm_id_valid(vm_id)) {
        return AGXW_VM_ERR_ARGUMENT;
    }
    slot = &table->slots[vm_id - 1u];
    if (slot->state != AGXW_VM_SLOT_LIVE || slot->vm_id != vm_id) {
        return AGXW_VM_ERR_NOT_FOUND;
    }
    *out_slot = *slot;
    return AGXW_VM_OK;
}

int agxw_vm_retain(struct agxw_vm_table *table, uint32_t vm_id)
{
    struct agxw_vm_slot *slot;

    if (table == NULL || !agxw_vm_id_valid(vm_id)) {
        return AGXW_VM_ERR_ARGUMENT;
    }
    slot = &table->slots[vm_id - 1u];
    if (slot->state != AGXW_VM_SLOT_LIVE || slot->vm_id != vm_id) {
        return AGXW_VM_ERR_NOT_FOUND;
    }
    if (slot->live_references == UINT32_MAX) {
        return AGXW_VM_ERR_CAPACITY;
    }
    slot->live_references++;
    return AGXW_VM_OK;
}

int agxw_vm_release(struct agxw_vm_table *table, uint32_t vm_id)
{
    struct agxw_vm_slot *slot;

    if (table == NULL || !agxw_vm_id_valid(vm_id)) {
        return AGXW_VM_ERR_ARGUMENT;
    }
    slot = &table->slots[vm_id - 1u];
    if (slot->state != AGXW_VM_SLOT_LIVE || slot->vm_id != vm_id) {
        return AGXW_VM_ERR_NOT_FOUND;
    }
    if (slot->live_references == 0u) {
        return AGXW_VM_ERR_STATE;
    }
    slot->live_references--;
    return AGXW_VM_OK;
}

int agxw_vm_create(struct agxw_vm_table *table,
                   const struct agxw_vm_backend *backend,
                   const struct agxw_vm_description *description,
                   uint32_t *out_vm_id, int32_t *out_backend_status)
{
    return agxw_vm_create_profile(agxw_profile_lookup(AGXW_PROFILE_G14), table,
        backend, description, out_vm_id, out_backend_status);
}
