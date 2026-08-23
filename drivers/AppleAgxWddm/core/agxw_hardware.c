/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_hardware.h"

static uint32_t agxw_hardware_stage_bit(uint32_t stage)
{
    return UINT32_C(1) << stage;
}

static int agxw_hardware_backend_complete(const struct agxw_hardware_ops *ops)
{
    uint32_t stage;

    if (ops == NULL || ops->context == NULL) {
        return 0;
    }
    for (stage = 0; stage < (uint32_t)AGXW_HW_STAGE_COUNT; stage++) {
        if (ops->acquire[stage] == NULL || ops->release[stage] == NULL) {
            return 0;
        }
    }
    return 1;
}

void agxw_hardware_state_init(struct agxw_hardware_state *state)
{
    unsigned char *bytes;
    uint32_t i;

    if (state == NULL) {
        return;
    }
    bytes = (unsigned char *)state;
    for (i = 0; i < (uint32_t)sizeof(*state); i++) {
        bytes[i] = 0;
    }
    state->failed_stage = AGXW_HW_NO_STAGE;
}

int agxw_hardware_start(struct agxw_hardware_state *state,
                        const struct agxw_hardware_ops *ops)
{
    uint32_t stage;

    if (state == NULL || ops == NULL) {
        return AGXW_HW_ERR_ARGUMENT;
    }
    if (state->started != 0u || state->transition_active != 0u ||
        state->acquired_mask != 0u) {
        return AGXW_HW_ERR_STATE;
    }
    if (!agxw_hardware_backend_complete(ops)) {
        return AGXW_HW_ERR_BACKEND_UNAVAILABLE;
    }

    state->failed_stage = AGXW_HW_NO_STAGE;
    state->backend_status = 0;
    state->start_backend_status = 0;
    state->transition_active = 1;

    for (stage = 0; stage < (uint32_t)AGXW_HW_STAGE_COUNT; stage++) {
        int32_t status = ops->acquire[stage](ops->context);

        if (status != 0) {
            uint32_t rollback_stage = stage;

            state->failed_stage = stage;
            state->backend_status = status;
            state->start_backend_status = status;

            /* Ordinarily only completed stages are released and the failed
             * acquire owns its local unwind. A backend that explicitly reports
             * ACQUIRE_RETAINED could not complete that local unwind: record it
             * as owned and begin rollback with its own release callback. */
            if (status == AGXW_HW_BACKEND_ACQUIRE_RETAINED) {
                state->acquired_mask |= agxw_hardware_stage_bit(stage);
                rollback_stage = stage + 1u;
            }
            while (rollback_stage != 0u) {
                uint32_t completed = rollback_stage - 1u;
                uint32_t bit = agxw_hardware_stage_bit(completed);
                int32_t release_status =
                    ops->release[completed](ops->context);

                if (release_status != 0) {
                    state->failed_stage = completed;
                    state->backend_status = release_status;
                    state->transition_active = 0;
                    return AGXW_HW_ERR_ROLLBACK;
                }
                state->acquired_mask &= ~bit;
                rollback_stage = completed;
            }
            state->transition_active = 0;
            return AGXW_HW_ERR_START;
        }
        state->acquired_mask |= agxw_hardware_stage_bit(stage);
    }

    state->started = 1;
    state->transition_active = 0;
    return AGXW_HW_OK;
}

int agxw_hardware_stop(struct agxw_hardware_state *state,
                       const struct agxw_hardware_ops *ops)
{
    uint32_t stage;

    if (state == NULL || ops == NULL) {
        return AGXW_HW_ERR_ARGUMENT;
    }
    if (state->transition_active != 0u) {
        return AGXW_HW_ERR_STATE;
    }
    if (state->acquired_mask == 0u) {
        state->started = 0;
        state->failed_stage = AGXW_HW_NO_STAGE;
        state->backend_status = 0;
        return AGXW_HW_OK;
    }
    if (!agxw_hardware_backend_complete(ops)) {
        return AGXW_HW_ERR_BACKEND_UNAVAILABLE;
    }

    state->transition_active = 1;
    stage = (uint32_t)AGXW_HW_STAGE_COUNT;
    while (stage != 0u) {
        uint32_t current = stage - 1u;
        uint32_t bit = agxw_hardware_stage_bit(current);

        if ((state->acquired_mask & bit) != 0u) {
            int32_t status = ops->release[current](ops->context);

            if (status != 0) {
                state->failed_stage = current;
                state->backend_status = status;
                state->transition_active = 0;
                return AGXW_HW_ERR_STOP;
            }
            state->acquired_mask &= ~bit;
        }
        stage = current;
    }

    state->started = 0;
    state->failed_stage = AGXW_HW_NO_STAGE;
    state->backend_status = 0;
    state->transition_active = 0;
    return AGXW_HW_OK;
}
