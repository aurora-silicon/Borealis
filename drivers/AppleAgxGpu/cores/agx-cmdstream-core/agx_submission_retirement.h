/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SUBMISSION_RETIREMENT_H
#define NTASI_AGX_SUBMISSION_RETIREMENT_H

/*
 * Allocation-free progress ledger for passive submission retirement.
 *
 * Platform code owns the copied heap allocation and Scene-slot records. This
 * state machine only advances after the corresponding platform operation
 * succeeds, so cleanup can stop on any error and resume without replaying a
 * retired token or losing the next token. No MMIO, firmware, or threading.
 */

#include "agx_heap_set.h"
#include "agx_submission_memory.h"
#include "agx_vm_heap.h"

#include <stdbool.h>
#include <stdint.h>

enum ntasi_agx_submission_retirement_status {
    NTASI_AGX_SUBMISSION_RETIREMENT_OK = 0,
    NTASI_AGX_SUBMISSION_RETIREMENT_ERR_ARGUMENT = -1,
    NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE = -2,
    NTASI_AGX_SUBMISSION_RETIREMENT_ERR_NOT_FOUND = -3,
};

struct ntasi_agx_submission_retirement {
    uint64_t token;
    uint64_t scene_mask;
    uint64_t rebind_mask;
    uint32_t global_remaining;
    uint32_t vm_remaining;
    bool tpc_pending;
    bool initialized;
};

int ntasi_agx_submission_retirement_init(
    uint64_t token, uint32_t global_count, uint32_t vm_count,
    uint64_t scene_mask, uint64_t rebind_mask, bool tpc_pending,
    struct ntasi_agx_submission_retirement *out);
int ntasi_agx_submission_retirement_next_global(
    const struct ntasi_agx_submission_retirement *state, uint32_t *index);
int ntasi_agx_submission_retirement_confirm_global(
    struct ntasi_agx_submission_retirement *state, uint32_t index);
int ntasi_agx_submission_retirement_next_vm(
    const struct ntasi_agx_submission_retirement *state, uint32_t *index);
int ntasi_agx_submission_retirement_confirm_vm(
    struct ntasi_agx_submission_retirement *state, uint32_t index);
int ntasi_agx_submission_retirement_confirm_tpc(
    struct ntasi_agx_submission_retirement *state);
int ntasi_agx_submission_retirement_next_scene(
    const struct ntasi_agx_submission_retirement *state,
    uint32_t *command_index);
int ntasi_agx_submission_retirement_confirm_scene(
    struct ntasi_agx_submission_retirement *state, uint32_t command_index);
int ntasi_agx_submission_retirement_confirm_rebind(
    struct ntasi_agx_submission_retirement *state);
bool ntasi_agx_submission_retirement_ready(
    const struct ntasi_agx_submission_retirement *state);
int ntasi_agx_submission_retirement_finish(
    struct ntasi_agx_submission_retirement *state);

#endif /* NTASI_AGX_SUBMISSION_RETIREMENT_H */
