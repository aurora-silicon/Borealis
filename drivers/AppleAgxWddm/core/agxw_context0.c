/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_context0.h"

static void agxw_context0_zero(void *value, uint32_t size)
{
    unsigned char *bytes = (unsigned char *)value;
    uint32_t i;

    for (i = 0; i < size; i++) {
        bytes[i] = 0;
    }
}

static int agxw_context0_physical_valid(uint64_t physical)
{
    return physical != 0u &&
           (physical & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) == 0u &&
           (physical >> 48) == 0u;
}

static int agxw_context0_ops_complete(const struct agxw_context0_ops *ops)
{
    return ops != NULL && ops->context != NULL &&
           ops->prepare_handoff != NULL && ops->allocate_root != NULL &&
           ops->free_root != NULL && ops->publish != NULL &&
           ops->unpublish != NULL && ops->tlbi != NULL &&
           ops->configure_users != NULL && ops->unconfigure_users != NULL;
}

void agxw_context0_state_init(struct agxw_context0_state *state)
{
    if (state != NULL) {
        agxw_context0_zero(state, (uint32_t)sizeof(*state));
    }
}

static void agxw_context0_free_owned_root(
    struct agxw_context0_state *state,
    const struct agxw_context0_ops *ops)
{
    if (state->root_allocated != 0u) {
        ops->free_root(ops->context, &state->root);
    }
    agxw_context0_zero(&state->root, (uint32_t)sizeof(state->root));
    state->root_allocated = 0;
    state->ttbr0 = 0;
    state->ttbr1 = 0;
}

int agxw_context0_start(struct agxw_context0_state *state,
                        const struct agxw_context0_ops *ops,
                        uint64_t kernel_ttbr1_physical)
{
    int32_t status;

    if (state == NULL || ops == NULL ||
        !agxw_context0_physical_valid(kernel_ttbr1_physical)) {
        return AGXW_CONTEXT0_ERR_ARGUMENT;
    }
    if (!agxw_context0_ops_complete(ops)) {
        return AGXW_CONTEXT0_ERR_PLATFORM_UNAVAILABLE;
    }
    if (state->started != 0u || state->transition_active != 0u ||
        state->root_allocated != 0u || state->published != 0u ||
        state->users_configured != 0u) {
        return AGXW_CONTEXT0_ERR_STATE;
    }

    state->transition_active = 1;
    state->platform_status = 0;
    state->start_platform_status = 0;
    status = ops->prepare_handoff(ops->context);
    if (status != 0) {
        state->platform_status = status;
        state->start_platform_status = status;
        state->transition_active = 0;
        return AGXW_CONTEXT0_ERR_PLATFORM;
    }

    status = ops->allocate_root(ops->context, &state->root);
    if (status != 0) {
        state->platform_status = status;
        state->start_platform_status = status;
        state->transition_active = 0;
        return AGXW_CONTEXT0_ERR_PLATFORM;
    }
    state->root_allocated = 1;
    if (!agxw_context0_physical_valid(state->root.physical_address) ||
        state->root.cpu_cookie == 0u) {
        agxw_context0_free_owned_root(state, ops);
        state->transition_active = 0;
        return AGXW_CONTEXT0_ERR_ROOT;
    }

    state->ttbr0 = ntasi_agx_uat_ttbr_encode(
        state->root.physical_address, 0);
    state->ttbr1 = ntasi_agx_uat_ttbr_encode(kernel_ttbr1_physical, 0);
    status = ops->publish(ops->context, state->ttbr0, state->ttbr1);
    if (status != 0) {
        state->platform_status = status;
        state->start_platform_status = status;
        agxw_context0_free_owned_root(state, ops);
        state->transition_active = 0;
        return AGXW_CONTEXT0_ERR_PLATFORM;
    }
    state->published = 1;
    ops->tlbi(ops->context);

    status = ops->configure_users(ops->context,
                                  kernel_ttbr1_physical);
    if (status != 0) {
        int32_t rollback_status;

        state->platform_status = status;
        state->start_platform_status = status;
        rollback_status = ops->unpublish(ops->context);
        if (rollback_status != 0) {
            state->platform_status = rollback_status;
            state->transition_active = 0;
            return AGXW_CONTEXT0_ERR_ROLLBACK;
        }
        state->published = 0;
        ops->tlbi(ops->context);
        agxw_context0_free_owned_root(state, ops);
        state->transition_active = 0;
        return AGXW_CONTEXT0_ERR_PLATFORM;
    }
    state->users_configured = 1;
    state->started = 1;
    state->transition_active = 0;
    return AGXW_CONTEXT0_OK;
}

int agxw_context0_stop(struct agxw_context0_state *state,
                       const struct agxw_context0_ops *ops)
{
    int32_t status;

    if (state == NULL || ops == NULL) {
        return AGXW_CONTEXT0_ERR_ARGUMENT;
    }
    if (!agxw_context0_ops_complete(ops)) {
        return AGXW_CONTEXT0_ERR_PLATFORM_UNAVAILABLE;
    }
    if (state->transition_active != 0u) {
        return AGXW_CONTEXT0_ERR_STATE;
    }
    if (state->root_allocated == 0u && state->published == 0u &&
        state->users_configured == 0u) {
        state->started = 0;
        state->platform_status = 0;
        return AGXW_CONTEXT0_OK;
    }

    state->transition_active = 1;
    if (state->users_configured != 0u) {
        status = ops->unconfigure_users(ops->context);
        if (status != 0) {
            state->platform_status = status;
            state->transition_active = 0;
            return AGXW_CONTEXT0_ERR_STOP;
        }
        state->users_configured = 0;
    }
    if (state->published != 0u) {
        status = ops->unpublish(ops->context);
        if (status != 0) {
            state->platform_status = status;
            state->transition_active = 0;
            return AGXW_CONTEXT0_ERR_STOP;
        }
        state->published = 0;
        ops->tlbi(ops->context);
    }
    agxw_context0_free_owned_root(state, ops);
    state->started = 0;
    state->platform_status = 0;
    state->transition_active = 0;
    return AGXW_CONTEXT0_OK;
}
