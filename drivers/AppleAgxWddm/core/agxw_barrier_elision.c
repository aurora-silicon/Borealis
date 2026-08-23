/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_barrier_elision.h"

#include <stddef.h>
#include <string.h>

static bool source_identity_matches(
    const struct agxw_barrier_source_snapshot *snapshot,
    const struct ntasi_agx_queue_store *queues)
{
    const struct ntasi_agx_queue_state *queue;
    const struct ntasi_agx_queue_pipe_state *pipe;
    const struct ntasi_agx_queue_slot_state *slot;

    if (snapshot->source_queue_id == 0u ||
        snapshot->source_queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL ||
        snapshot->source_queue_generation == 0u ||
        snapshot->source_pipe >= NTASI_AGX_QUEUE_PIPE_COUNT ||
        snapshot->source_slot >= NTASI_AGX_QUEUE_EVENT_SLOTS)
        return false;
    queue = &queues->queues[snapshot->source_queue_id - 1u];
    pipe = &queue->pipes[snapshot->source_pipe];
    slot = &queues->slots[snapshot->source_slot];
    return queue->in_use && !queue->faulted &&
           queue->generation == snapshot->source_queue_generation &&
           pipe->event_slot == snapshot->source_slot &&
           pipe->submitted_stamp == snapshot->source_target_stamp &&
           ntasi_agx_stamp_reached(
               pipe->completed_stamp, snapshot->source_target_stamp) &&
           slot->in_use &&
           slot->queue_id == snapshot->source_queue_id &&
           slot->queue_generation == snapshot->source_queue_generation &&
           slot->pipe == snapshot->source_pipe;
}

void agxw_barrier_terminal_receipt_clear(
    struct agxw_barrier_terminal_receipt *receipt)
{
    if (receipt != NULL)
        memset(receipt, 0, sizeof(*receipt));
}

bool agxw_barrier_terminal_receipt_publish(
    struct agxw_barrier_terminal_receipt *receipt, uint64_t token,
    uint32_t scheduler_fence_id, uint32_t queue_id,
    uint32_t queue_generation, uint32_t target_stamp, uint32_t pipe,
    bool scheduler_notified, bool ledger_committed, bool succeeded,
    bool faulted)
{
    struct agxw_barrier_terminal_receipt next;

    if (receipt == NULL || token == 0u || queue_id == 0u ||
        queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL || queue_generation == 0u ||
        pipe >= NTASI_AGX_QUEUE_PIPE_COUNT || !scheduler_notified ||
        !ledger_committed || !succeeded || faulted)
        return false;
    memset(&next, 0, sizeof(next));
    next.token = token;
    next.scheduler_fence_id = scheduler_fence_id;
    next.queue_id = queue_id;
    next.queue_generation = queue_generation;
    next.target_stamp = target_stamp;
    next.pipe = (uint8_t)pipe;
    next.valid = true;
    *receipt = next;
    return true;
}

static bool terminal_receipt_matches(
    const struct agxw_barrier_source_snapshot *snapshot,
    const struct agxw_barrier_terminal_receipt *receipt)
{
    return receipt != NULL && receipt->valid && receipt->token != 0u &&
           receipt->token == snapshot->source_terminal_token &&
           receipt->scheduler_fence_id ==
               snapshot->source_scheduler_fence_id &&
           receipt->queue_id == snapshot->source_queue_id &&
           receipt->queue_generation ==
               snapshot->source_queue_generation &&
           receipt->pipe == snapshot->source_pipe &&
           receipt->target_stamp == snapshot->source_target_stamp;
}

bool agxw_barrier_elision_apply(
    struct ntasi_agx_submit_plan *plan, uint32_t command_index,
    uint32_t barrier_kind,
    const struct agxw_barrier_source_snapshot *snapshot,
    const struct ntasi_agx_queue_store *queues,
    const struct agxw_barrier_terminal_receipt *receipt,
    enum agxw_barrier_elision_reason *out_reason)
{
    struct ntasi_agx_submit_hw_command *command;
    uint32_t destination_pipe;
    uint8_t barrier_bit;

    if (out_reason != NULL)
        *out_reason = AGXW_BARRIER_ELISION_REASON_NONE;
    if (plan == NULL || snapshot == NULL || queues == NULL ||
        receipt == NULL || command_index >= plan->hardware_command_count ||
        barrier_kind >= 2u)
        return false;
    command = &plan->commands[command_index];
    barrier_bit = (uint8_t)(1u << barrier_kind);
    if ((command->explicit_barrier_mask & barrier_bit) == 0u) {
        if (out_reason != NULL)
            *out_reason = AGXW_BARRIER_ELISION_REASON_NOT_EXPLICIT;
        return false;
    }
    if (command->explicit_barrier_index[barrier_kind] != 0u) {
        if (out_reason != NULL)
            *out_reason =
                AGXW_BARRIER_ELISION_REASON_NOT_PRIOR_SUBMISSION;
        return false;
    }
    if (!snapshot->backing_invalidated) {
        if (out_reason != NULL)
            *out_reason =
                AGXW_BARRIER_ELISION_REASON_BACKING_NOT_INVALIDATED;
        return false;
    }
    if (snapshot->source_pipe != (barrier_kind == 0u ? 1u : 2u) ||
        !source_identity_matches(snapshot, queues)) {
        if (out_reason != NULL)
            *out_reason = AGXW_BARRIER_ELISION_REASON_SOURCE_IDENTITY;
        return false;
    }
    if (!ntasi_agx_stamp_reached(
            snapshot->driver_stamp, snapshot->source_target_stamp) ||
        !ntasi_agx_stamp_reached(
            snapshot->firmware_stamp, snapshot->source_target_stamp)) {
        if (out_reason != NULL)
            *out_reason = AGXW_BARRIER_ELISION_REASON_STAMPS_NOT_REACHED;
        return false;
    }
    if (!terminal_receipt_matches(snapshot, receipt)) {
        if (out_reason != NULL)
            *out_reason = AGXW_BARRIER_ELISION_REASON_SOURCE_NOT_RETIRED;
        return false;
    }
    destination_pipe =
        command->cmd_type == NTASI_KMD_UAPI_CMD_RENDER ? 0u :
        command->cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE ? 2u :
        NTASI_AGX_QUEUE_PIPE_COUNT;
    if (destination_pipe >= NTASI_AGX_QUEUE_PIPE_COUNT ||
        plan->command_count[destination_pipe] == 0u) {
        if (out_reason != NULL)
            *out_reason = AGXW_BARRIER_ELISION_REASON_PLAN_COUNT;
        return false;
    }

    command->explicit_barrier_mask &= (uint8_t)~barrier_bit;
    plan->command_count[destination_pipe]--;
    if (out_reason != NULL)
        *out_reason = AGXW_BARRIER_ELISION_REASON_ELIDED;
    return true;
}
