/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_submit.h"

#include <string.h>

int agxw_submit_fence_waits_ready(
    const struct agxw_submit_private *private_data, uint32_t private_size,
    agxw_submit_fence_read_fn read, void *read_context)
{
    const struct agxw_submit_fence_dependency *dependencies;
    uint32_t count;
    uint32_t index;

    if (private_data == NULL)
        return AGXW_SUBMIT_FENCE_ERR_ARGUMENT;
    if (agxw_submit_private_validate(private_data, private_size) != 0)
        return AGXW_SUBMIT_FENCE_ERR_PRIVATE;
    if (private_data->version != AGXW_SUBMIT_PRIVATE_VERSION_V4)
        return AGXW_SUBMIT_FENCE_READY;
    count = ((const struct agxw_submit_private_v4 *)private_data)->
        fence_dependency_count;
    dependencies = agxw_submit_private_fence_dependencies(private_data);
    if (count != 0u && dependencies == NULL)
        return AGXW_SUBMIT_FENCE_ERR_PRIVATE;
    for (index = 0u; index < count; index++) {
        uint64_t current;

        if ((dependencies[index].flags & AGXW_SUBMIT_FENCE_WAIT) == 0u)
            break;
        if (read == NULL ||
            read(read_context, dependencies[index].current_gpu_va,
                 &current) != 0)
            return AGXW_SUBMIT_FENCE_ERR_READ;
        if (current < dependencies[index].value)
            return AGXW_SUBMIT_FENCE_PENDING;
    }
    return AGXW_SUBMIT_FENCE_READY;
}

int agxw_submit_preflight_build(
    const uint8_t *cmdbuf, size_t cmdbuf_size,
    const struct agxw_submit_private *private_data, uint32_t private_size,
    bool prior_render_event, bool prior_compute_event,
    struct agxw_submit_preflight *out)
{
    if (out == NULL)
        return AGXW_SUBMIT_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    if (cmdbuf == NULL || cmdbuf_size == 0u || private_data == NULL)
        return AGXW_SUBMIT_ERR_ARGUMENT;
    if (agxw_submit_private_validate(private_data, private_size) != 0)
        return AGXW_SUBMIT_ERR_PRIVATE;
    /* These are dxgkrnl-owned D3DKMT handles, not AGX firmware ids.  The
     * version-1 WDDM path has no legal allocation/sync lookup callback here:
     * scheduler completion is SubmissionFenceId and UMD signals its output
     * synchronization objects after SubmitCommand.  Refuse handles rather
     * than accidentally publishing their numeric values to firmware. */
    if (private_data->out_sync_count != 0u)
        return AGXW_SUBMIT_ERR_SYNC;
    if (private_data->result_allocation != 0u)
        return AGXW_SUBMIT_ERR_PRIVATE;
    if (ntasi_agx_submit_plan_build(
            cmdbuf, cmdbuf_size, prior_render_event,
            prior_compute_event, &out->plan) != NTASI_AGX_SUBMIT_PLAN_OK) {
        memset(out, 0, sizeof(*out));
        return AGXW_SUBMIT_ERR_PLAN;
    }
    return AGXW_SUBMIT_OK;
}

static void agxw_submit_transaction_reset(
    struct agxw_submit_transaction *transaction)
{
    memset(transaction, 0, sizeof(*transaction));
}

int agxw_submit_transaction_reserve(
    struct ntasi_agx_queue_store *queues, uint32_t queue_id,
    const uint32_t command_count[NTASI_AGX_QUEUE_PIPE_COUNT],
    const uint32_t event_count[NTASI_AGX_QUEUE_PIPE_COUNT],
    struct agxw_submit_transaction *transaction)
{
    int rc;

    if (queues == NULL || command_count == NULL || event_count == NULL ||
        transaction == NULL || queue_id == 0u)
        return AGXW_SUBMIT_TRANSACTION_ERR_ARGUMENT;
    if (transaction->state != AGXW_SUBMIT_TRANSACTION_EMPTY)
        return AGXW_SUBMIT_TRANSACTION_ERR_STATE;

    agxw_submit_transaction_reset(transaction);
    rc = ntasi_agx_queue_prepare(
        queues, queue_id, command_count, event_count,
        NULL, 0u, &transaction->reservation);
    if (rc != NTASI_AGX_QUEUE_OK)
        return AGXW_SUBMIT_TRANSACTION_ERR_QUEUE;
    transaction->state = AGXW_SUBMIT_TRANSACTION_RESERVED;
    return AGXW_SUBMIT_TRANSACTION_OK;
}

int agxw_submit_transaction_materialize(
    struct ntasi_agx_queue_store *queues,
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps
        timestamps[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    struct agxw_submit_transaction *transaction)
{
    int rc;

    if (queues == NULL || submit == NULL || memory == NULL ||
        bindings == NULL || resources == NULL || timestamps == NULL ||
        scene_slot == NULL || transaction == NULL)
        return AGXW_SUBMIT_TRANSACTION_ERR_ARGUMENT;
    if (transaction->state != AGXW_SUBMIT_TRANSACTION_RESERVED ||
        transaction->reservation.token == 0u)
        return AGXW_SUBMIT_TRANSACTION_ERR_STATE;

    rc = ntasi_agx_submission_materialize_ex(
        submit, memory, bindings, &transaction->reservation, resources,
        timestamps, scene_slot, &transaction->materialized,
        &transaction->materialize_diag);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK) {
        struct ntasi_agx_submission_materialize_diag diag =
            transaction->materialize_diag;

        (void)ntasi_agx_queue_abort(queues, transaction->reservation.token);
        agxw_submit_transaction_reset(transaction);
        transaction->materialize_diag = diag;
        return AGXW_SUBMIT_TRANSACTION_ERR_MATERIALIZE;
    }
    rc = ntasi_agx_submission_shadow_ring_compose(
        &transaction->reservation, &transaction->materialized,
        NTASI_AGX_G14X_WQ_ENTRY_COUNT, &transaction->shadow);
    if (rc != NTASI_AGX_SUBMISSION_RING_OK) {
        (void)ntasi_agx_queue_abort(queues, transaction->reservation.token);
        agxw_submit_transaction_reset(transaction);
        return AGXW_SUBMIT_TRANSACTION_ERR_RING;
    }
    transaction->state = AGXW_SUBMIT_TRANSACTION_PREPARED;
    return AGXW_SUBMIT_TRANSACTION_OK;
}

int agxw_submit_transaction_prepare(
    struct ntasi_agx_queue_store *queues, uint32_t queue_id,
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps
        timestamps[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    struct agxw_submit_transaction *transaction)
{
    int result;

    if (submit == NULL)
        return AGXW_SUBMIT_TRANSACTION_ERR_ARGUMENT;
    result = agxw_submit_transaction_reserve(
        queues, queue_id, submit->command_count, submit->event_count,
        transaction);
    if (result != AGXW_SUBMIT_TRANSACTION_OK)
        return result;
    return agxw_submit_transaction_materialize(
        queues, submit, memory, bindings, resources, timestamps,
        scene_slot, transaction);
}

int agxw_submit_transaction_arm(
    struct ntasi_agx_queue_store *queues,
    struct agxw_submit_transaction *transaction,
    uint64_t submission_fence_id, bool backing_durable,
    bool scheduler_fence_owned)
{
    if (queues == NULL || transaction == NULL)
        return AGXW_SUBMIT_TRANSACTION_ERR_ARGUMENT;
    if (transaction->state != AGXW_SUBMIT_TRANSACTION_PREPARED ||
        transaction->reservation.token == 0u)
        return AGXW_SUBMIT_TRANSACTION_ERR_STATE;
    if (!backing_durable || !scheduler_fence_owned)
        return AGXW_SUBMIT_TRANSACTION_ERR_DURABILITY;
    if (ntasi_agx_queue_arm(queues, transaction->reservation.token) !=
        NTASI_AGX_QUEUE_OK)
        return AGXW_SUBMIT_TRANSACTION_ERR_QUEUE;
    transaction->submission_fence_id = submission_fence_id;
    transaction->state = AGXW_SUBMIT_TRANSACTION_ARMED;
    return AGXW_SUBMIT_TRANSACTION_OK;
}

int agxw_submit_transaction_abort(
    struct ntasi_agx_queue_store *queues,
    struct agxw_submit_transaction *transaction, bool live_visibility)
{
    int rc;

    if (queues == NULL || transaction == NULL)
        return AGXW_SUBMIT_TRANSACTION_ERR_ARGUMENT;
    if (transaction->state != AGXW_SUBMIT_TRANSACTION_RESERVED &&
        transaction->state != AGXW_SUBMIT_TRANSACTION_PREPARED &&
        transaction->state != AGXW_SUBMIT_TRANSACTION_ARMED)
        return AGXW_SUBMIT_TRANSACTION_ERR_STATE;
    if (live_visibility)
        return AGXW_SUBMIT_TRANSACTION_ERR_DURABILITY;
    if (transaction->state == AGXW_SUBMIT_TRANSACTION_ARMED) {
        rc = ntasi_agx_queue_unarm_retained(
            queues, transaction->reservation.token);
        if (rc != NTASI_AGX_QUEUE_OK)
            return AGXW_SUBMIT_TRANSACTION_ERR_QUEUE;
    }
    rc = ntasi_agx_queue_abort(queues, transaction->reservation.token);
    if (rc != NTASI_AGX_QUEUE_OK)
        return AGXW_SUBMIT_TRANSACTION_ERR_QUEUE;
    agxw_submit_transaction_reset(transaction);
    return AGXW_SUBMIT_TRANSACTION_OK;
}

int agxw_submit_transaction_publish(
    struct ntasi_agx_queue_store *queues,
    struct agxw_submit_transaction *transaction,
    bool live_ring_visible, bool transport_accepted,
    bool completion_route_ready)
{
    if (queues == NULL || transaction == NULL)
        return AGXW_SUBMIT_TRANSACTION_ERR_ARGUMENT;
    if (transaction->state != AGXW_SUBMIT_TRANSACTION_ARMED ||
        transaction->reservation.token == 0u)
        return AGXW_SUBMIT_TRANSACTION_ERR_STATE;
    if (!live_ring_visible || !transport_accepted ||
        !completion_route_ready)
        return AGXW_SUBMIT_TRANSACTION_ERR_DURABILITY;
    if (ntasi_agx_queue_publish(queues, transaction->reservation.token) !=
        NTASI_AGX_QUEUE_OK)
        return AGXW_SUBMIT_TRANSACTION_ERR_QUEUE;
    transaction->state = AGXW_SUBMIT_TRANSACTION_PUBLISHED;
    return AGXW_SUBMIT_TRANSACTION_OK;
}
