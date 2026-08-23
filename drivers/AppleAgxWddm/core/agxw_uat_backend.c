/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_uat_backend.h"

static void agxw_uat_zero(void *value, uint32_t size)
{
    unsigned char *bytes = (unsigned char *)value;
    uint32_t i;

    for (i = 0; i < size; i++) {
        bytes[i] = 0;
    }
}

static int agxw_uat_vm_id_valid(uint32_t vm_id)
{
    return vm_id != 0u && vm_id <= AGXW_VM_MAX_USER_CONTEXTS;
}

static int agxw_uat_physical_root_valid(uint64_t physical_address)
{
    return physical_address != 0u &&
           (physical_address & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) == 0u &&
           (physical_address >> 48) == 0u;
}

static int agxw_uat_platform_complete(
    const struct agxw_uat_platform_ops *ops)
{
    return ops != NULL && ops->context != NULL &&
           ops->allocate_root != NULL && ops->free_root != NULL &&
           ops->publish != NULL && ops->unpublish != NULL &&
           ops->tlbi_asid != NULL;
}

void agxw_uat_backend_init(struct agxw_uat_backend *backend,
                           const struct agxw_uat_platform_ops *ops)
{
    if (backend == NULL) {
        return;
    }
    agxw_uat_zero(backend, (uint32_t)sizeof(*backend));
    if (ops != NULL) {
        backend->ops = *ops;
    }
}

int agxw_uat_backend_configure_kernel_root(
    struct agxw_uat_backend *backend,
    uint64_t kernel_ttbr1_physical)
{
    if (backend == NULL ||
        !agxw_uat_physical_root_valid(kernel_ttbr1_physical)) {
        return AGXW_UAT_BACKEND_ERR_ARGUMENT;
    }
    if (!agxw_uat_platform_complete(&backend->ops)) {
        return AGXW_UAT_BACKEND_ERR_PLATFORM_UNAVAILABLE;
    }
    if (backend->live_count != 0u) {
        return AGXW_UAT_BACKEND_ERR_BUSY;
    }
    backend->kernel_ttbr1_physical = kernel_ttbr1_physical;
    backend->kernel_root_configured = 1;
    return AGXW_UAT_BACKEND_OK;
}

int agxw_uat_backend_unconfigure_kernel_root(
    struct agxw_uat_backend *backend)
{
    if (backend == NULL) {
        return AGXW_UAT_BACKEND_ERR_ARGUMENT;
    }
    if (backend->live_count != 0u) {
        return AGXW_UAT_BACKEND_ERR_BUSY;
    }
    backend->kernel_ttbr1_physical = 0;
    backend->kernel_root_configured = 0;
    return AGXW_UAT_BACKEND_OK;
}

int agxw_uat_backend_context_create(
    struct agxw_uat_backend *backend,
    uint32_t vm_id,
    int32_t *out_platform_status)
{
    struct agxw_uat_context *context;
    struct agxw_uat_page root;
    int32_t platform_status;

    if (out_platform_status != NULL) {
        *out_platform_status = 0;
    }
    if (backend == NULL || out_platform_status == NULL ||
        !agxw_uat_vm_id_valid(vm_id)) {
        return AGXW_UAT_BACKEND_ERR_ARGUMENT;
    }
    if (!agxw_uat_platform_complete(&backend->ops)) {
        return AGXW_UAT_BACKEND_ERR_PLATFORM_UNAVAILABLE;
    }
    if (backend->kernel_root_configured == 0u) {
        return AGXW_UAT_BACKEND_ERR_NOT_CONFIGURED;
    }
    context = &backend->contexts[vm_id - 1u];
    if (context->state != AGXW_UAT_CONTEXT_FREE) {
        return AGXW_UAT_BACKEND_ERR_STATE;
    }

    agxw_uat_zero(&root, (uint32_t)sizeof(root));
    platform_status = backend->ops.allocate_root(
        backend->ops.context, vm_id, 1u, &root);
    if (platform_status != 0) {
        *out_platform_status = platform_status;
        return AGXW_UAT_BACKEND_ERR_PLATFORM;
    }
    if (!agxw_uat_physical_root_valid(root.physical_address) ||
        root.cpu_cookie == 0u) {
        backend->ops.free_root(backend->ops.context, vm_id, &root);
        return AGXW_UAT_BACKEND_ERR_ROOT;
    }

    context->root = root;
    context->vm_id = vm_id;
    context->root_owned = 1;
    context->ttbr0 = ntasi_agx_uat_ttbr_encode(
        root.physical_address, (uint16_t)vm_id);
    context->ttbr1 = ntasi_agx_uat_ttbr_encode(
        backend->kernel_ttbr1_physical, (uint16_t)vm_id);

    platform_status = backend->ops.publish(
        backend->ops.context, vm_id, context->ttbr0, context->ttbr1);
    if (platform_status != 0) {
        *out_platform_status = platform_status;
        backend->ops.free_root(backend->ops.context, vm_id, &context->root);
        agxw_uat_zero(context, (uint32_t)sizeof(*context));
        return AGXW_UAT_BACKEND_ERR_PLATFORM;
    }
    backend->ops.tlbi_asid(backend->ops.context, vm_id);
    context->state = AGXW_UAT_CONTEXT_PUBLISHED;
    backend->live_count++;
    return AGXW_UAT_BACKEND_OK;
}

int agxw_uat_backend_context_destroy(
    struct agxw_uat_backend *backend,
    uint32_t vm_id,
    int32_t *out_platform_status)
{
    struct agxw_uat_context *context;
    int32_t platform_status;

    if (out_platform_status != NULL) {
        *out_platform_status = 0;
    }
    if (backend == NULL || out_platform_status == NULL ||
        !agxw_uat_vm_id_valid(vm_id)) {
        return AGXW_UAT_BACKEND_ERR_ARGUMENT;
    }
    if (!agxw_uat_platform_complete(&backend->ops)) {
        return AGXW_UAT_BACKEND_ERR_PLATFORM_UNAVAILABLE;
    }
    context = &backend->contexts[vm_id - 1u];
    if (context->state == AGXW_UAT_CONTEXT_FREE) {
        return AGXW_UAT_BACKEND_ERR_NOT_FOUND;
    }
    if (context->state != AGXW_UAT_CONTEXT_PUBLISHED ||
        context->vm_id != vm_id) {
        return AGXW_UAT_BACKEND_ERR_STATE;
    }

    platform_status = backend->ops.unpublish(backend->ops.context, vm_id);
    if (platform_status != 0) {
        *out_platform_status = platform_status;
        return AGXW_UAT_BACKEND_ERR_PLATFORM;
    }
    backend->ops.tlbi_asid(backend->ops.context, vm_id);
    if (context->root_owned != 0u) {
        backend->ops.free_root(backend->ops.context, vm_id, &context->root);
    }
    agxw_uat_zero(context, (uint32_t)sizeof(*context));
    backend->live_count--;
    return AGXW_UAT_BACKEND_OK;
}

int agxw_uat_backend_context_set_root(
    struct agxw_uat_backend *backend,
    uint32_t vm_id,
    uint64_t root_physical_address,
    int32_t *out_platform_status)
{
    struct agxw_uat_context *context;
    struct agxw_uat_page old_root;
    uint64_t new_ttbr0;
    int32_t platform_status;
    uint8_t old_root_owned;

    if (out_platform_status != NULL) {
        *out_platform_status = 0;
    }
    if (backend == NULL || out_platform_status == NULL ||
        !agxw_uat_vm_id_valid(vm_id) ||
        !agxw_uat_physical_root_valid(root_physical_address)) {
        return AGXW_UAT_BACKEND_ERR_ARGUMENT;
    }
    if (!agxw_uat_platform_complete(&backend->ops)) {
        return AGXW_UAT_BACKEND_ERR_PLATFORM_UNAVAILABLE;
    }
    context = &backend->contexts[vm_id - 1u];
    if (context->state == AGXW_UAT_CONTEXT_FREE) {
        return AGXW_UAT_BACKEND_ERR_NOT_FOUND;
    }
    if (context->state != AGXW_UAT_CONTEXT_PUBLISHED ||
        context->vm_id != vm_id) {
        return AGXW_UAT_BACKEND_ERR_STATE;
    }
    if (context->root.physical_address == root_physical_address) {
        return AGXW_UAT_BACKEND_OK;
    }

    new_ttbr0 = ntasi_agx_uat_ttbr_encode(
        root_physical_address, (uint16_t)vm_id);
    platform_status = backend->ops.publish(
        backend->ops.context, vm_id, new_ttbr0, context->ttbr1);
    if (platform_status != 0) {
        *out_platform_status = platform_status;
        return AGXW_UAT_BACKEND_ERR_PLATFORM;
    }
    backend->ops.tlbi_asid(backend->ops.context, vm_id);

    old_root = context->root;
    old_root_owned = context->root_owned;
    agxw_uat_zero(&context->root, (uint32_t)sizeof(context->root));
    context->root.physical_address = root_physical_address;
    context->ttbr0 = new_ttbr0;
    context->root_owned = 0;
    if (old_root_owned != 0u) {
        backend->ops.free_root(backend->ops.context, vm_id, &old_root);
    }
    return AGXW_UAT_BACKEND_OK;
}

int agxw_uat_backend_context_lookup(
    const struct agxw_uat_backend *backend,
    uint32_t vm_id,
    struct agxw_uat_context *out_context)
{
    const struct agxw_uat_context *context;

    if (backend == NULL || out_context == NULL ||
        !agxw_uat_vm_id_valid(vm_id)) {
        return AGXW_UAT_BACKEND_ERR_ARGUMENT;
    }
    context = &backend->contexts[vm_id - 1u];
    if (context->state != AGXW_UAT_CONTEXT_PUBLISHED ||
        context->vm_id != vm_id) {
        return AGXW_UAT_BACKEND_ERR_NOT_FOUND;
    }
    *out_context = *context;
    return AGXW_UAT_BACKEND_OK;
}

static int agxw_uat_backend_replay_context_valid(
    const struct agxw_uat_backend *backend,
    uint32_t vm_id,
    const struct agxw_uat_context *context)
{
    uint64_t physical;
    uint16_t asid;

    if (context->state == AGXW_UAT_CONTEXT_FREE)
        return 1;
    return context->state == AGXW_UAT_CONTEXT_PUBLISHED &&
           context->vm_id == vm_id && context->ttbr0 != 0u &&
           context->ttbr1 != 0u &&
           ntasi_agx_uat_ttbr_decode(
               context->ttbr0, &physical, &asid) == NTASI_AGX_UAT_OK &&
           asid == (uint16_t)vm_id &&
           physical == context->root.physical_address &&
           ntasi_agx_uat_ttbr_decode(
               context->ttbr1, &physical, &asid) == NTASI_AGX_UAT_OK &&
           asid == (uint16_t)vm_id &&
           physical == backend->kernel_ttbr1_physical;
}

int agxw_uat_backend_replay_validate(
    const struct agxw_uat_backend *backend)
{
    uint32_t live_count = 0u;
    uint32_t vm_id;

    if (backend == NULL)
        return AGXW_UAT_BACKEND_ERR_ARGUMENT;
    if (backend->kernel_root_configured == 0u ||
        !agxw_uat_physical_root_valid(backend->kernel_ttbr1_physical))
        return AGXW_UAT_BACKEND_ERR_NOT_CONFIGURED;
    for (vm_id = 1u; vm_id <= AGXW_VM_MAX_USER_CONTEXTS; vm_id++) {
        const struct agxw_uat_context *context =
            &backend->contexts[vm_id - 1u];

        if (!agxw_uat_backend_replay_context_valid(
                backend, vm_id, context))
            return AGXW_UAT_BACKEND_ERR_STATE;
        if (context->state == AGXW_UAT_CONTEXT_PUBLISHED)
            live_count++;
    }
    return live_count == backend->live_count
               ? AGXW_UAT_BACKEND_OK
               : AGXW_UAT_BACKEND_ERR_STATE;
}

int agxw_uat_backend_replay_slot(
    const struct agxw_uat_backend *backend,
    uint32_t vm_id,
    uint64_t *out_ttbr0,
    uint64_t *out_ttbr1)
{
    const struct agxw_uat_context *context;

    if (backend == NULL || out_ttbr0 == NULL || out_ttbr1 == NULL ||
        !agxw_uat_vm_id_valid(vm_id))
        return AGXW_UAT_BACKEND_ERR_ARGUMENT;
    *out_ttbr0 = 0u;
    *out_ttbr1 = 0u;
    if (backend->kernel_root_configured == 0u)
        return AGXW_UAT_BACKEND_ERR_NOT_CONFIGURED;
    context = &backend->contexts[vm_id - 1u];
    if (!agxw_uat_backend_replay_context_valid(
            backend, vm_id, context))
        return AGXW_UAT_BACKEND_ERR_STATE;
    if (context->state == AGXW_UAT_CONTEXT_PUBLISHED) {
        *out_ttbr0 = context->ttbr0;
        *out_ttbr1 = context->ttbr1;
    }
    return AGXW_UAT_BACKEND_OK;
}
