/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_submission_retirement.h"

#include <string.h>

static int state_valid(const struct ntasi_agx_submission_retirement *state)
{
    return state != NULL && state->initialized && state->token != 0;
}

int ntasi_agx_submission_retirement_init(
    uint64_t token, uint32_t global_count, uint32_t vm_count,
    uint64_t scene_mask, uint64_t rebind_mask, bool tpc_pending,
    struct ntasi_agx_submission_retirement *out)
{
    struct ntasi_agx_submission_retirement result;

    if (out == NULL || token == 0 || global_count == 0 ||
        global_count > NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS ||
        vm_count > NTASI_AGX_VM_HEAP_MAX_ALLOCATIONS ||
        (rebind_mask & ~scene_mask) != 0 ||
        tpc_pending != (scene_mask != 0))
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_ARGUMENT;
    memset(&result, 0, sizeof(result));
    result.token = token;
    result.scene_mask = scene_mask;
    result.rebind_mask = rebind_mask;
    result.global_remaining = global_count;
    result.vm_remaining = vm_count;
    result.tpc_pending = tpc_pending;
    result.initialized = true;
    *out = result;
    return NTASI_AGX_SUBMISSION_RETIREMENT_OK;
}

static int next_reverse(uint32_t remaining, uint32_t *index)
{
    if (index == NULL)
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_ARGUMENT;
    if (remaining == 0)
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_NOT_FOUND;
    *index = remaining - 1u;
    return NTASI_AGX_SUBMISSION_RETIREMENT_OK;
}

int ntasi_agx_submission_retirement_next_global(
    const struct ntasi_agx_submission_retirement *state, uint32_t *index)
{
    if (!state_valid(state))
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE;
    return next_reverse(state->global_remaining, index);
}

int ntasi_agx_submission_retirement_confirm_global(
    struct ntasi_agx_submission_retirement *state, uint32_t index)
{
    if (!state_valid(state) || state->global_remaining == 0 ||
        index != state->global_remaining - 1u)
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE;
    state->global_remaining--;
    return NTASI_AGX_SUBMISSION_RETIREMENT_OK;
}

int ntasi_agx_submission_retirement_next_vm(
    const struct ntasi_agx_submission_retirement *state, uint32_t *index)
{
    if (!state_valid(state))
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE;
    return next_reverse(state->vm_remaining, index);
}

int ntasi_agx_submission_retirement_confirm_vm(
    struct ntasi_agx_submission_retirement *state, uint32_t index)
{
    if (!state_valid(state) || state->vm_remaining == 0 ||
        index != state->vm_remaining - 1u)
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE;
    state->vm_remaining--;
    return NTASI_AGX_SUBMISSION_RETIREMENT_OK;
}

int ntasi_agx_submission_retirement_confirm_tpc(
    struct ntasi_agx_submission_retirement *state)
{
    if (!state_valid(state) || !state->tpc_pending)
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE;
    state->tpc_pending = false;
    return NTASI_AGX_SUBMISSION_RETIREMENT_OK;
}

int ntasi_agx_submission_retirement_next_scene(
    const struct ntasi_agx_submission_retirement *state,
    uint32_t *command_index)
{
    uint32_t index;

    if (!state_valid(state))
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE;
    if (command_index == NULL)
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_ARGUMENT;
    if (state->scene_mask == 0)
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_NOT_FOUND;
    for (index = 0; index < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; index++) {
        if ((state->scene_mask & (UINT64_C(1) << index)) != 0) {
            *command_index = index;
            return NTASI_AGX_SUBMISSION_RETIREMENT_OK;
        }
    }
    return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE;
}

int ntasi_agx_submission_retirement_confirm_scene(
    struct ntasi_agx_submission_retirement *state, uint32_t command_index)
{
    uint32_t expected;

    if (!state_valid(state) ||
        ntasi_agx_submission_retirement_next_scene(state, &expected) !=
            NTASI_AGX_SUBMISSION_RETIREMENT_OK ||
        command_index != expected)
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE;
    state->scene_mask &= ~(UINT64_C(1) << command_index);
    return NTASI_AGX_SUBMISSION_RETIREMENT_OK;
}

int ntasi_agx_submission_retirement_confirm_rebind(
    struct ntasi_agx_submission_retirement *state)
{
    if (!state_valid(state) || state->scene_mask != 0 ||
        state->rebind_mask == 0)
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE;
    state->rebind_mask = 0;
    return NTASI_AGX_SUBMISSION_RETIREMENT_OK;
}

bool ntasi_agx_submission_retirement_ready(
    const struct ntasi_agx_submission_retirement *state)
{
    return state_valid(state) && state->global_remaining == 0 &&
           state->vm_remaining == 0 && state->scene_mask == 0 &&
           state->rebind_mask == 0 && !state->tpc_pending;
}

int ntasi_agx_submission_retirement_finish(
    struct ntasi_agx_submission_retirement *state)
{
    if (!ntasi_agx_submission_retirement_ready(state))
        return NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE;
    memset(state, 0, sizeof(*state));
    return NTASI_AGX_SUBMISSION_RETIREMENT_OK;
}
