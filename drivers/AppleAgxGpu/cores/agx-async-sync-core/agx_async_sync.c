/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_async_sync.h"

#include <limits.h>
#include <stddef.h>
#include <string.h>

static struct ntasi_agx_async_fence *
find_fence(struct ntasi_agx_async_fence_store *store, uint64_t token)
{
    uint32_t i;

    if (store == NULL || token == 0)
        return NULL;
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_FENCES; i++)
        if (store->fences[i].in_use && store->fences[i].token == token)
            return &store->fences[i];
    return NULL;
}

static const struct ntasi_agx_async_fence *
find_fence_const(const struct ntasi_agx_async_fence_store *store,
                 uint64_t token)
{
    uint32_t i;

    if (store == NULL || token == 0)
        return NULL;
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_FENCES; i++)
        if (store->fences[i].in_use && store->fences[i].token == token)
            return &store->fences[i];
    return NULL;
}

static struct ntasi_agx_async_output_binding *
find_output(struct ntasi_agx_async_fence_store *store, uint64_t key)
{
    uint32_t i;

    if (store == NULL || key == 0)
        return NULL;
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_OUTPUTS; i++)
        if (store->outputs[i].in_use && store->outputs[i].key == key)
            return &store->outputs[i];
    return NULL;
}

static const struct ntasi_agx_async_output_binding *
find_output_const(const struct ntasi_agx_async_fence_store *store,
                  uint64_t key)
{
    uint32_t i;

    if (store == NULL || key == 0)
        return NULL;
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_OUTPUTS; i++)
        if (store->outputs[i].in_use && store->outputs[i].key == key)
            return &store->outputs[i];
    return NULL;
}

static uint32_t free_fence_slot(const struct ntasi_agx_async_fence_store *store)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_ASYNC_MAX_FENCES; i++)
        if (!store->fences[i].in_use)
            return i;
    return NTASI_AGX_ASYNC_NO_SLOT;
}

static uint32_t free_output_slot(const struct ntasi_agx_async_fence_store *store)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_ASYNC_MAX_OUTPUTS; i++)
        if (!store->outputs[i].in_use)
            return i;
    return NTASI_AGX_ASYNC_NO_SLOT;
}

static uint32_t free_submission_slot(
    const struct ntasi_agx_async_scheduler *scheduler)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++)
        if (scheduler->submissions[i].state ==
            NTASI_AGX_ASYNC_SUBMISSION_FREE)
            return i;
    return NTASI_AGX_ASYNC_NO_SLOT;
}

static struct ntasi_agx_async_submission *
find_submission(struct ntasi_agx_async_scheduler *scheduler, uint64_t token,
                uint32_t *out_slot)
{
    uint32_t i;

    if (scheduler == NULL || token == 0)
        return NULL;
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++) {
        if (scheduler->submissions[i].state !=
                NTASI_AGX_ASYNC_SUBMISSION_FREE &&
            scheduler->submissions[i].token == token) {
            if (out_slot != NULL)
                *out_slot = i;
            return &scheduler->submissions[i];
        }
    }
    return NULL;
}

static bool output_key_seen(const uint64_t *keys, uint32_t before,
                            uint64_t key)
{
    uint32_t i;

    for (i = 0; i < before; i++)
        if (keys[i] == key)
            return true;
    return false;
}

static bool queue_head_ready(const struct ntasi_agx_async_scheduler *scheduler,
                             const struct ntasi_agx_async_queue *queue)
{
    if (queue->head == NTASI_AGX_ASYNC_NO_SLOT)
        return false;
    return scheduler->submissions[queue->head].state ==
           NTASI_AGX_ASYNC_SUBMISSION_READY;
}

static bool queue_schedule_if_ready(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_queue *queue)
{
    if (!queue->worker_pending && queue_head_ready(scheduler, queue)) {
        queue->worker_pending = true;
        return true;
    }
    return false;
}

static void unlink_submission(struct ntasi_agx_async_scheduler *scheduler,
                              uint32_t slot)
{
    struct ntasi_agx_async_submission *record = &scheduler->submissions[slot];
    struct ntasi_agx_async_queue *queue =
        &scheduler->queues[record->queue_id - 1u];

    if (record->previous == NTASI_AGX_ASYNC_NO_SLOT)
        queue->head = record->next;
    else
        scheduler->submissions[record->previous].next = record->next;
    if (record->next == NTASI_AGX_ASYNC_NO_SLOT)
        queue->tail = record->previous;
    else
        scheduler->submissions[record->next].previous = record->previous;
    queue->count--;
}

static int terminal_release(struct ntasi_agx_async_scheduler *scheduler,
                            struct ntasi_agx_async_fence_store *fences,
                            uint32_t slot,
                            struct ntasi_agx_async_terminal *out_terminal)
{
    struct ntasi_agx_async_submission *record = &scheduler->submissions[slot];
    struct ntasi_agx_async_queue *queue =
        &scheduler->queues[record->queue_id - 1u];
    uint64_t completion_token = record->completion_fence_token;
    uintptr_t context_cookie = record->context_cookie;
    uint64_t submission_token = record->token;
    uint32_t i;
    bool enqueue;
    bool worker_owned;
    bool was_head;
    int rc;

    worker_owned = record->state == NTASI_AGX_ASYNC_SUBMISSION_WORKER ||
                   record->state == NTASI_AGX_ASYNC_SUBMISSION_IN_FLIGHT;
    was_head = queue->head == slot;
    rc = ntasi_agx_async_signal(scheduler, fences, completion_token, &enqueue);
    if (rc != NTASI_AGX_ASYNC_OK)
        return rc;
    for (i = 0; i < record->input_count; i++) {
        rc = ntasi_agx_async_fence_release(
            fences, record->input_fence_tokens[i]);
        if (rc != NTASI_AGX_ASYNC_OK)
            return NTASI_AGX_ASYNC_ERR_STATE;
    }
    rc = ntasi_agx_async_fence_release(fences, completion_token);
    if (rc != NTASI_AGX_ASYNC_OK)
        return NTASI_AGX_ASYNC_ERR_STATE;

    unlink_submission(scheduler, slot);
    memset(record, 0, sizeof(*record));
    /* A cancel may retire a READY head after a worker was already queued.  In
     * that case the queued worker can consume the new head and must not be
     * duplicated.  A taken/published worker, in contrast, owns no pending
     * wake after worker_take() and may expose a follower on completion. */
    if (worker_owned ||
        (was_head && queue->worker_pending &&
         !queue_head_ready(scheduler, queue)))
        queue->worker_pending = false;
    if (queue_schedule_if_ready(scheduler, queue))
        enqueue = true;
    out_terminal->submission_token = submission_token;
    out_terminal->context_cookie = context_cookie;
    out_terminal->completion_fence_token = completion_token;
    out_terminal->enqueue_passive_worker = enqueue;
    return NTASI_AGX_ASYNC_OK;
}

void ntasi_agx_async_fence_store_init(
    struct ntasi_agx_async_fence_store *store)
{
    if (store == NULL)
        return;
    memset(store, 0, sizeof(*store));
    store->next_token = 1;
}

int ntasi_agx_async_fence_create(
    struct ntasi_agx_async_fence_store *store, bool signaled,
    uint64_t *out_token)
{
    uint32_t slot;
    uint64_t token;

    if (store == NULL || out_token == NULL || store->next_token == 0)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    slot = free_fence_slot(store);
    if (slot == NTASI_AGX_ASYNC_NO_SLOT)
        return NTASI_AGX_ASYNC_ERR_NO_SPACE;
    token = store->next_token++;
    if (store->next_token == 0)
        store->next_token = 0;
    store->fences[slot].in_use = true;
    store->fences[slot].signaled = signaled;
    store->fences[slot].token = token;
    store->fences[slot].refs = 1;
    *out_token = token;
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_fence_retain(
    struct ntasi_agx_async_fence_store *store, uint64_t token)
{
    struct ntasi_agx_async_fence *fence = find_fence(store, token);

    if (fence == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    if (fence->refs == UINT32_MAX)
        return NTASI_AGX_ASYNC_ERR_NO_SPACE;
    fence->refs++;
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_fence_release(
    struct ntasi_agx_async_fence_store *store, uint64_t token)
{
    struct ntasi_agx_async_fence *fence = find_fence(store, token);

    if (fence == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    if (fence->refs == 0)
        return NTASI_AGX_ASYNC_ERR_STATE;
    fence->refs--;
    if (fence->refs == 0)
        memset(fence, 0, sizeof(*fence));
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_fence_is_signaled(
    const struct ntasi_agx_async_fence_store *store, uint64_t token,
    bool *out_signaled)
{
    const struct ntasi_agx_async_fence *fence =
        find_fence_const(store, token);

    if (out_signaled == NULL)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    if (fence == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    *out_signaled = fence->signaled;
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_output_snapshot(
    struct ntasi_agx_async_fence_store *store, uint64_t key,
    uint64_t *out_fence_token)
{
    struct ntasi_agx_async_output_binding *binding;
    int rc;

    if (store == NULL || key == 0 || out_fence_token == NULL)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    binding = find_output(store, key);
    if (binding == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    rc = ntasi_agx_async_fence_retain(store, binding->fence_token);
    if (rc != NTASI_AGX_ASYNC_OK)
        return rc;
    *out_fence_token = binding->fence_token;
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_output_query(
    const struct ntasi_agx_async_fence_store *store, uint64_t key,
    uint64_t *out_fence_token, bool *out_signaled)
{
    const struct ntasi_agx_async_output_binding *binding;
    const struct ntasi_agx_async_fence *fence;

    if (store == NULL || key == 0 || out_fence_token == NULL ||
        out_signaled == NULL)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    binding = find_output_const(store, key);
    if (binding == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    fence = find_fence_const(store, binding->fence_token);
    if (fence == NULL)
        return NTASI_AGX_ASYNC_ERR_STATE;
    *out_fence_token = binding->fence_token;
    *out_signaled = fence->signaled;
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_output_bind(
    struct ntasi_agx_async_fence_store *store, uint64_t key,
    uint64_t fence_token)
{
    struct ntasi_agx_async_output_binding *binding;
    uint64_t old_token = 0;
    uint32_t slot;
    int rc;

    if (store == NULL || key == 0 || fence_token == 0)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    if (find_fence(store, fence_token) == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    binding = find_output(store, key);
    if (binding == NULL) {
        slot = free_output_slot(store);
        if (slot == NTASI_AGX_ASYNC_NO_SLOT)
            return NTASI_AGX_ASYNC_ERR_NO_SPACE;
        binding = &store->outputs[slot];
    } else {
        old_token = binding->fence_token;
        if (old_token == fence_token)
            return NTASI_AGX_ASYNC_OK;
    }
    rc = ntasi_agx_async_fence_retain(store, fence_token);
    if (rc != NTASI_AGX_ASYNC_OK)
        return rc;
    if (!binding->in_use) {
        binding->in_use = true;
        binding->key = key;
    }
    binding->fence_token = fence_token;
    if (old_token != 0) {
        rc = ntasi_agx_async_fence_release(store, old_token);
        if (rc != NTASI_AGX_ASYNC_OK)
            return NTASI_AGX_ASYNC_ERR_STATE;
    }
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_output_unbind(
    struct ntasi_agx_async_fence_store *store, uint64_t key)
{
    struct ntasi_agx_async_output_binding *binding;
    uint64_t token;
    int rc;

    if (store == NULL || key == 0)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    binding = find_output(store, key);
    if (binding == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    token = binding->fence_token;
    rc = ntasi_agx_async_fence_release(store, token);
    if (rc != NTASI_AGX_ASYNC_OK)
        return NTASI_AGX_ASYNC_ERR_STATE;
    memset(binding, 0, sizeof(*binding));
    return NTASI_AGX_ASYNC_OK;
}

void ntasi_agx_async_scheduler_init(
    struct ntasi_agx_async_scheduler *scheduler)
{
    uint32_t i;

    if (scheduler == NULL)
        return;
    memset(scheduler, 0, sizeof(*scheduler));
    scheduler->next_submission_token = 1;
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_QUEUES; i++) {
        scheduler->queues[i].head = NTASI_AGX_ASYNC_NO_SLOT;
        scheduler->queues[i].tail = NTASI_AGX_ASYNC_NO_SLOT;
    }
}

int ntasi_agx_async_queue_open(
    struct ntasi_agx_async_scheduler *scheduler, uint32_t queue_id,
    uint32_t *out_generation)
{
    struct ntasi_agx_async_queue *queue;

    if (scheduler == NULL || out_generation == NULL || queue_id == 0 ||
        queue_id > NTASI_AGX_ASYNC_MAX_QUEUES)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    queue = &scheduler->queues[queue_id - 1u];
    if (queue->open)
        return NTASI_AGX_ASYNC_ERR_BUSY;
    queue->generation++;
    if (queue->generation == 0)
        return NTASI_AGX_ASYNC_ERR_NO_SPACE;
    queue->open = true;
    queue->worker_pending = false;
    queue->head = NTASI_AGX_ASYNC_NO_SLOT;
    queue->tail = NTASI_AGX_ASYNC_NO_SLOT;
    queue->count = 0;
    *out_generation = queue->generation;
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_queue_close(
    struct ntasi_agx_async_scheduler *scheduler, uint32_t queue_id,
    uint32_t generation)
{
    struct ntasi_agx_async_queue *queue;

    if (scheduler == NULL || queue_id == 0 ||
        queue_id > NTASI_AGX_ASYNC_MAX_QUEUES || generation == 0)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    queue = &scheduler->queues[queue_id - 1u];
    if (!queue->open)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    if (queue->generation != generation)
        return NTASI_AGX_ASYNC_ERR_STALE;
    if (queue->count != 0)
        return NTASI_AGX_ASYNC_ERR_BUSY;
    queue->open = false;
    queue->worker_pending = false;
    return NTASI_AGX_ASYNC_OK;
}

static int accept_preflight(
    const struct ntasi_agx_async_scheduler *scheduler,
    const struct ntasi_agx_async_fence_store *fences,
    const struct ntasi_agx_async_submit *submit, uint32_t *out_record_slot)
{
    const struct ntasi_agx_async_queue *queue;
    uint32_t new_output_count = 0;
    uint32_t free_output_count = 0;
    uint32_t i;

    if (scheduler == NULL || fences == NULL || submit == NULL ||
        out_record_slot == NULL || submit->queue_id == 0 ||
        submit->queue_id > NTASI_AGX_ASYNC_MAX_QUEUES ||
        submit->queue_generation == 0 || submit->context_cookie == 0 ||
        submit->input_count > NTASI_AGX_ASYNC_MAX_SYNCS ||
        submit->output_count > NTASI_AGX_ASYNC_MAX_SYNCS ||
        (submit->input_count != 0 && submit->input_fence_tokens == NULL) ||
        (submit->output_count != 0 && submit->output_keys == NULL) ||
        scheduler->next_submission_token == 0 || fences->next_token == 0)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    queue = &scheduler->queues[submit->queue_id - 1u];
    if (!queue->open)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    if (queue->generation != submit->queue_generation)
        return NTASI_AGX_ASYNC_ERR_STALE;
    *out_record_slot = free_submission_slot(scheduler);
    if (*out_record_slot == NTASI_AGX_ASYNC_NO_SLOT ||
        free_fence_slot(fences) == NTASI_AGX_ASYNC_NO_SLOT)
        return NTASI_AGX_ASYNC_ERR_NO_SPACE;
    for (i = 0; i < submit->input_count; i++) {
        const struct ntasi_agx_async_fence *fence =
            find_fence_const(fences, submit->input_fence_tokens[i]);
        uint32_t duplicate_refs = 0;
        uint32_t j;

        if (fence == NULL)
            return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
        /* Check the aggregate retain count once, at the first occurrence. */
        if (output_key_seen(submit->input_fence_tokens, i,
                            submit->input_fence_tokens[i]))
            continue;
        for (j = i; j < submit->input_count; j++)
            if (submit->input_fence_tokens[j] ==
                submit->input_fence_tokens[i])
                duplicate_refs++;
        if (fence->refs > UINT32_MAX - duplicate_refs)
            return NTASI_AGX_ASYNC_ERR_NO_SPACE;
    }
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_OUTPUTS; i++)
        if (!fences->outputs[i].in_use)
            free_output_count++;
    for (i = 0; i < submit->output_count; i++) {
        if (submit->output_keys[i] == 0)
            return NTASI_AGX_ASYNC_ERR_ARGUMENT;
        if (!output_key_seen(submit->output_keys, i,
                             submit->output_keys[i]) &&
            find_output_const(fences, submit->output_keys[i]) == NULL)
            new_output_count++;
    }
    if (new_output_count > free_output_count)
        return NTASI_AGX_ASYNC_ERR_NO_SPACE;
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_accept(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences,
    const struct ntasi_agx_async_submit *submit,
    uint64_t *out_submission_token, uint64_t *out_completion_fence_token,
    bool *out_enqueue_passive_worker)
{
    struct ntasi_agx_async_submission *record;
    struct ntasi_agx_async_queue *queue;
    uint64_t completion_token;
    uint32_t record_slot;
    uint32_t i;
    int rc;

    if (out_submission_token == NULL || out_completion_fence_token == NULL ||
        out_enqueue_passive_worker == NULL)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    rc = accept_preflight(scheduler, fences, submit, &record_slot);
    if (rc != NTASI_AGX_ASYNC_OK)
        return rc;
    rc = ntasi_agx_async_fence_create(fences, false, &completion_token);
    if (rc != NTASI_AGX_ASYNC_OK)
        return rc;

    record = &scheduler->submissions[record_slot];
    memset(record, 0, sizeof(*record));
    record->state = NTASI_AGX_ASYNC_SUBMISSION_WAITING;
    record->token = scheduler->next_submission_token++;
    record->owner_cookie = submit->owner_cookie;
    record->context_cookie = submit->context_cookie;
    record->queue_id = submit->queue_id;
    record->queue_generation = submit->queue_generation;
    record->previous = NTASI_AGX_ASYNC_NO_SLOT;
    record->next = NTASI_AGX_ASYNC_NO_SLOT;
    record->input_count = submit->input_count;
    record->output_count = submit->output_count;
    record->completion_fence_token = completion_token;

    for (i = 0; i < submit->input_count; i++) {
        const struct ntasi_agx_async_fence *fence;

        /* Preflight proved every retain succeeds. */
        (void)ntasi_agx_async_fence_retain(
            fences, submit->input_fence_tokens[i]);
        record->input_fence_tokens[i] = submit->input_fence_tokens[i];
        fence = find_fence_const(fences, submit->input_fence_tokens[i]);
        if (fence != NULL && !fence->signaled)
            record->pending_mask |= UINT64_C(1) << i;
    }
    for (i = 0; i < submit->output_count; i++) {
        struct ntasi_agx_async_output_binding *binding;
        uint64_t old_token = 0;

        record->output_keys[i] = submit->output_keys[i];
        if (output_key_seen(submit->output_keys, i, submit->output_keys[i]))
            continue;
        binding = find_output(fences, submit->output_keys[i]);
        if (binding == NULL) {
            uint32_t output_slot = free_output_slot(fences);
            binding = &fences->outputs[output_slot];
            binding->in_use = true;
            binding->key = submit->output_keys[i];
        } else {
            old_token = binding->fence_token;
        }
        (void)ntasi_agx_async_fence_retain(fences, completion_token);
        binding->fence_token = completion_token;
        if (old_token != 0)
            (void)ntasi_agx_async_fence_release(fences, old_token);
    }

    queue = &scheduler->queues[submit->queue_id - 1u];
    record->previous = queue->tail;
    if (queue->tail == NTASI_AGX_ASYNC_NO_SLOT)
        queue->head = record_slot;
    else
        scheduler->submissions[queue->tail].next = record_slot;
    queue->tail = record_slot;
    queue->count++;
    if (record->pending_mask == 0)
        record->state = NTASI_AGX_ASYNC_SUBMISSION_READY;

    *out_submission_token = record->token;
    *out_completion_fence_token = completion_token;
    *out_enqueue_passive_worker = queue_schedule_if_ready(scheduler, queue);
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_signal(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences, uint64_t fence_token,
    bool *out_enqueue_passive_worker)
{
    struct ntasi_agx_async_fence *fence;
    uint32_t i;
    bool enqueue = false;

    if (scheduler == NULL || fences == NULL ||
        out_enqueue_passive_worker == NULL)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    fence = find_fence(fences, fence_token);
    if (fence == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    fence->signaled = true;
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++) {
        struct ntasi_agx_async_submission *record =
            &scheduler->submissions[i];
        uint32_t j;

        if (record->state != NTASI_AGX_ASYNC_SUBMISSION_WAITING)
            continue;
        for (j = 0; j < record->input_count; j++)
            if (record->input_fence_tokens[j] == fence_token)
                record->pending_mask &= ~(UINT64_C(1) << j);
        if (record->pending_mask == 0)
            record->state = NTASI_AGX_ASYNC_SUBMISSION_READY;
    }
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_QUEUES; i++)
        if (scheduler->queues[i].open &&
            queue_schedule_if_ready(scheduler, &scheduler->queues[i]))
            enqueue = true;
    *out_enqueue_passive_worker = enqueue;
    return NTASI_AGX_ASYNC_OK;
}

static int worker_take_queue(struct ntasi_agx_async_scheduler *scheduler,
                             struct ntasi_agx_async_queue *queue,
                             struct ntasi_agx_async_ready *out_ready)
{
    struct ntasi_agx_async_submission *record;

    if (!queue->worker_pending || !queue_head_ready(scheduler, queue))
        return NTASI_AGX_ASYNC_ERR_STATE;
    record = &scheduler->submissions[queue->head];
    record->state = NTASI_AGX_ASYNC_SUBMISSION_WORKER;
    queue->worker_pending = false;
    out_ready->submission_token = record->token;
    out_ready->owner_cookie = record->owner_cookie;
    out_ready->context_cookie = record->context_cookie;
    out_ready->completion_fence_token = record->completion_fence_token;
    out_ready->queue_id = record->queue_id;
    out_ready->queue_generation = record->queue_generation;
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_worker_take(
    struct ntasi_agx_async_scheduler *scheduler, uint32_t queue_id,
    uint32_t generation, struct ntasi_agx_async_ready *out_ready)
{
    struct ntasi_agx_async_queue *queue;

    if (scheduler == NULL || out_ready == NULL || queue_id == 0 ||
        queue_id > NTASI_AGX_ASYNC_MAX_QUEUES || generation == 0)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    queue = &scheduler->queues[queue_id - 1u];
    if (!queue->open)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    if (queue->generation != generation)
        return NTASI_AGX_ASYNC_ERR_STALE;
    return worker_take_queue(scheduler, queue, out_ready);
}

int ntasi_agx_async_worker_take_next(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_ready *out_ready)
{
    uint32_t i;

    if (scheduler == NULL || out_ready == NULL)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_QUEUES; i++) {
        struct ntasi_agx_async_queue *queue = &scheduler->queues[i];

        if (queue->open && queue->worker_pending &&
            queue_head_ready(scheduler, queue))
            return worker_take_queue(scheduler, queue, out_ready);
    }
    return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
}

int ntasi_agx_async_worker_publish(
    struct ntasi_agx_async_scheduler *scheduler, uint64_t submission_token)
{
    struct ntasi_agx_async_submission *record =
        find_submission(scheduler, submission_token, NULL);

    if (record == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    if (record->state != NTASI_AGX_ASYNC_SUBMISSION_WORKER)
        return NTASI_AGX_ASYNC_ERR_STATE;
    record->state = NTASI_AGX_ASYNC_SUBMISSION_IN_FLIGHT;
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_worker_defer(
    struct ntasi_agx_async_scheduler *scheduler, uint64_t submission_token,
    bool *out_enqueue_passive_worker)
{
    struct ntasi_agx_async_submission *record;
    struct ntasi_agx_async_queue *queue;

    if (scheduler == NULL || out_enqueue_passive_worker == NULL)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    record = find_submission(scheduler, submission_token, NULL);
    if (record == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    if (record->state != NTASI_AGX_ASYNC_SUBMISSION_WORKER)
        return NTASI_AGX_ASYNC_ERR_STATE;
    queue = &scheduler->queues[record->queue_id - 1u];
    if (queue->head == NTASI_AGX_ASYNC_NO_SLOT ||
        &scheduler->submissions[queue->head] != record)
        return NTASI_AGX_ASYNC_ERR_STATE;
    record->state = NTASI_AGX_ASYNC_SUBMISSION_READY;
    *out_enqueue_passive_worker = queue_schedule_if_ready(scheduler, queue);
    return NTASI_AGX_ASYNC_OK;
}

int ntasi_agx_async_finish(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences, uint64_t submission_token,
    struct ntasi_agx_async_terminal *out_terminal)
{
    struct ntasi_agx_async_submission *record;
    struct ntasi_agx_async_queue *queue;
    uint32_t slot;

    if (scheduler == NULL || fences == NULL || out_terminal == NULL)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    record = find_submission(scheduler, submission_token, &slot);
    if (record == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    if (record->state != NTASI_AGX_ASYNC_SUBMISSION_WORKER &&
        record->state != NTASI_AGX_ASYNC_SUBMISSION_IN_FLIGHT)
        return NTASI_AGX_ASYNC_ERR_STATE;
    queue = &scheduler->queues[record->queue_id - 1u];
    if (queue->head != slot)
        return NTASI_AGX_ASYNC_ERR_STATE;
    return terminal_release(scheduler, fences, slot, out_terminal);
}

int ntasi_agx_async_cancel(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences, uint64_t submission_token,
    struct ntasi_agx_async_terminal *out_terminal)
{
    struct ntasi_agx_async_submission *record;
    uint32_t slot;

    if (scheduler == NULL || fences == NULL || out_terminal == NULL)
        return NTASI_AGX_ASYNC_ERR_ARGUMENT;
    record = find_submission(scheduler, submission_token, &slot);
    if (record == NULL)
        return NTASI_AGX_ASYNC_ERR_NOT_FOUND;
    if (record->state != NTASI_AGX_ASYNC_SUBMISSION_WAITING &&
        record->state != NTASI_AGX_ASYNC_SUBMISSION_READY)
        return NTASI_AGX_ASYNC_ERR_BUSY;
    return terminal_release(scheduler, fences, slot, out_terminal);
}
