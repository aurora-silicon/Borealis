/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agxw_lifecycle.h"

static int agxw_lifecycle_valid(const struct agxw_lifecycle_state *state)
{
    return state != 0 && state->phase <= AGXW_LIFECYCLE_REMOVED &&
           state->stop_boundary <= AGXW_LIFECYCLE_BOUNDARY_DISPLAY_RELEASED;
}

void agxw_lifecycle_init(struct agxw_lifecycle_state *state)
{
    if (state == 0)
        return;
    state->phase = AGXW_LIFECYCLE_COLD;
    state->stop_boundary = AGXW_LIFECYCLE_BOUNDARY_NONE;
    state->epoch = 0u;
    state->last_status = 0;
}

int agxw_lifecycle_begin_start(struct agxw_lifecycle_state *state)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_COLD)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_STARTING;
    state->stop_boundary = AGXW_LIFECYCLE_BOUNDARY_NONE;
    state->last_status = 0;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_begin_retained_start(
    struct agxw_lifecycle_state *state)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_RETAINED ||
        state->stop_boundary < AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_STARTING;
    state->last_status = 0;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_start_succeeded(struct agxw_lifecycle_state *state)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_STARTING)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_LIVE;
    state->stop_boundary = AGXW_LIFECYCLE_BOUNDARY_NONE;
    state->epoch++;
    state->last_status = 0;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_start_failed(struct agxw_lifecycle_state *state,
                                int32_t status,
                                uint32_t ownership_retained)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_STARTING)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = ownership_retained != 0u
                       ? AGXW_LIFECYCLE_STOP_FAILED_CLOSED
                       : AGXW_LIFECYCLE_COLD;
    state->stop_boundary = ownership_retained != 0u
                               ? AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED
                               : AGXW_LIFECYCLE_BOUNDARY_NONE;
    state->last_status = status;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_retained_start_failed(
    struct agxw_lifecycle_state *state, int32_t status)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_STARTING ||
        state->stop_boundary < AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_RETAINED;
    state->last_status = status;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_begin_stop(struct agxw_lifecycle_state *state)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase == AGXW_LIFECYCLE_RETAINED ||
        state->phase == AGXW_LIFECYCLE_COLD)
        return AGXW_LIFECYCLE_ALREADY;
    if (state->phase != AGXW_LIFECYCLE_LIVE &&
        state->phase != AGXW_LIFECYCLE_STOP_FAILED_CLOSED)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_STOPPING;
    state->last_status = 0;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_advance_stop(
    struct agxw_lifecycle_state *state,
    enum agxw_lifecycle_stop_boundary boundary)
{
    if (!agxw_lifecycle_valid(state) ||
        boundary > AGXW_LIFECYCLE_BOUNDARY_DISPLAY_RELEASED)
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if ((state->phase != AGXW_LIFECYCLE_STOPPING &&
         state->phase != AGXW_LIFECYCLE_RETAINED) ||
        (uint32_t)boundary < state->stop_boundary)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->stop_boundary = (uint32_t)boundary;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_stop_failed(struct agxw_lifecycle_state *state,
                               int32_t status)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_STOPPING)
        return AGXW_LIFECYCLE_ERR_STATE;
    if (state->stop_boundary < AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED) {
        state->phase = AGXW_LIFECYCLE_LIVE;
        state->stop_boundary = AGXW_LIFECYCLE_BOUNDARY_NONE;
    } else {
        state->phase = AGXW_LIFECYCLE_STOP_FAILED_CLOSED;
    }
    state->last_status = status;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_stop_fail_closed(struct agxw_lifecycle_state *state,
                                    int32_t status)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_STOPPING)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_STOP_FAILED_CLOSED;
    state->last_status = status;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_stop_succeeded_cold(
    struct agxw_lifecycle_state *state)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_STOPPING)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_COLD;
    state->stop_boundary = AGXW_LIFECYCLE_BOUNDARY_NONE;
    state->last_status = 0;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_stop_retained(struct agxw_lifecycle_state *state)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_STOPPING ||
        state->stop_boundary < AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_RETAINED;
    state->last_status = 0;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_begin_finalize(struct agxw_lifecycle_state *state)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_RETAINED)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_FINALIZING;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_finalize_failed(struct agxw_lifecycle_state *state,
                                   int32_t status)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_FINALIZING)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_RETAINED;
    state->last_status = status;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_finalize_succeeded(struct agxw_lifecycle_state *state)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_FINALIZING)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_COLD;
    state->stop_boundary = AGXW_LIFECYCLE_BOUNDARY_NONE;
    state->last_status = 0;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_begin_remove(struct agxw_lifecycle_state *state)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_COLD)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_REMOVING;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_remove_failed(struct agxw_lifecycle_state *state,
                                 int32_t status)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_REMOVING)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_COLD;
    state->last_status = status;
    return AGXW_LIFECYCLE_OK;
}

int agxw_lifecycle_remove_succeeded(struct agxw_lifecycle_state *state)
{
    if (!agxw_lifecycle_valid(state))
        return AGXW_LIFECYCLE_ERR_ARGUMENT;
    if (state->phase != AGXW_LIFECYCLE_REMOVING)
        return AGXW_LIFECYCLE_ERR_STATE;
    state->phase = AGXW_LIFECYCLE_REMOVED;
    state->last_status = 0;
    return AGXW_LIFECYCLE_OK;
}
