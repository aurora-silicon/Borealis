/* SPDX-License-Identifier: MIT */

#include "agxw_completion.h"

#include <string.h>

static bool reservation_valid(
    const struct ntasi_agx_queue_reservation *reservation)
{
    return reservation != NULL && reservation->token != 0u &&
           reservation->queue_id != 0u &&
           reservation->queue_id <= NTASI_AGX_QUEUE_MAX_LOGICAL &&
           reservation->queue_generation != 0u;
}

static bool fence_matches(
    const struct agxw_completion_fence_owner *fence,
    uint64_t token, uint32_t queue_id, uint32_t queue_generation)
{
    return fence != NULL && fence->token == token &&
           fence->queue_id == queue_id &&
           fence->queue_generation == queue_generation;
}

static bool notification_matches(
    const struct agxw_completion_fence_owner *fence,
    const struct agxw_completion_notification *notification)
{
    return notification != NULL &&
           fence_matches(fence, notification->token,
                         notification->queue_id,
                         notification->queue_generation) &&
           fence->submission_fence_id ==
               notification->submission_fence_id;
}

void agxw_completion_store_init(struct agxw_completion_store *store)
{
    if (store == NULL)
        return;
    memset(store, 0, sizeof(*store));
    ntasi_agx_submission_owner_store_init(&store->owners);
}

int agxw_completion_owner_register(
    struct agxw_completion_store *store,
    const struct ntasi_agx_queue_reservation *reservation,
    uint32_t submission_fence_id, uint32_t *out_owner_slot)
{
    uint32_t slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    int rc;

    if (store == NULL || !reservation_valid(reservation) ||
        out_owner_slot == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    *out_owner_slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    rc = ntasi_agx_submission_owner_register(
        &store->owners, reservation->token, reservation->queue_id,
        reservation->queue_generation, &slot);
    if (rc != NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_OWNER;
    if (slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        store->fences[slot].token != 0u) {
        (void)ntasi_agx_submission_owner_abort(
            &store->owners, slot, reservation->token);
        return AGXW_COMPLETION_ERR_STATE;
    }
    store->fences[slot].token = reservation->token;
    store->fences[slot].queue_id = reservation->queue_id;
    store->fences[slot].queue_generation = reservation->queue_generation;
    store->fences[slot].submission_fence_id = submission_fence_id;
    *out_owner_slot = slot;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_owner_arm(
    struct agxw_completion_store *store, uint32_t owner_slot,
    const struct ntasi_agx_queue_reservation *reservation)
{
    if (store == NULL || owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        !reservation_valid(reservation))
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (!fence_matches(&store->fences[owner_slot], reservation->token,
                       reservation->queue_id,
                       reservation->queue_generation) ||
        store->fences[owner_slot].published ||
        store->fences[owner_slot].notification_in_progress)
        return AGXW_COMPLETION_ERR_STATE;
    if (ntasi_agx_submission_owner_validate_prepared(
            &store->owners, owner_slot, reservation->token,
            reservation->queue_id, reservation->queue_generation) !=
        NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_OWNER;
    if (ntasi_agx_submission_owner_arm(
            &store->owners, owner_slot, reservation->token) !=
        NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_OWNER;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_owner_unarm(
    struct agxw_completion_store *store, uint32_t owner_slot,
    uint64_t token)
{
    if (store == NULL || owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (store->fences[owner_slot].token != token ||
        store->fences[owner_slot].published ||
        store->fences[owner_slot].notification_in_progress)
        return AGXW_COMPLETION_ERR_STATE;
    if (ntasi_agx_submission_owner_unarm(
            &store->owners, owner_slot, token) !=
        NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_OWNER;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_owner_abort(
    struct agxw_completion_store *store, uint32_t owner_slot,
    uint64_t token)
{
    if (store == NULL || owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (store->fences[owner_slot].token != token ||
        store->fences[owner_slot].published ||
        store->fences[owner_slot].notification_in_progress)
        return AGXW_COMPLETION_ERR_STATE;
    if (ntasi_agx_submission_owner_abort(
            &store->owners, owner_slot, token) !=
        NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_OWNER;
    memset(&store->fences[owner_slot], 0,
           sizeof(store->fences[owner_slot]));
    return AGXW_COMPLETION_OK;
}

int agxw_completion_owner_publish(
    struct agxw_completion_store *store, uint32_t owner_slot,
    uint64_t token)
{
    const struct ntasi_agx_submission_owner_record *owner;

    if (store == NULL || owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    owner = &store->owners.records[owner_slot];
    if (store->fences[owner_slot].token != token ||
        owner->token != token ||
        owner->state != NTASI_AGX_SUBMISSION_OWNER_ARMED ||
        store->fences[owner_slot].published ||
        store->fences[owner_slot].notification_in_progress)
        return AGXW_COMPLETION_ERR_STATE;
    store->fences[owner_slot].published = true;
    return AGXW_COMPLETION_OK;
}

static int validate_completion_actions(
    const struct agxw_completion_store *store,
    const struct ntasi_agx_event_completion_transaction *completion)
{
    uint32_t i;

    for (i = 0; i < completion->action_count; i++) {
        const struct ntasi_agx_event_completion_action *action =
            &completion->actions[i];
        const struct ntasi_agx_submission_owner_record *owner;
        const struct agxw_completion_fence_owner *fence;

        if (action->owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX)
            return AGXW_COMPLETION_ERR_OWNER;
        owner = &store->owners.records[action->owner_slot];
        fence = &store->fences[action->owner_slot];
        if (!fence_matches(fence, action->token, action->queue_id,
                           action->queue_generation) ||
            owner->token != action->token ||
            owner->queue_id != action->queue_id ||
            owner->queue_generation != action->queue_generation ||
            fence->notification_in_progress)
            return AGXW_COMPLETION_ERR_OWNER;
        if (action->kind == NTASI_AGX_EVENT_COMPLETION_ACTION_ABORT) {
            if (owner->state != NTASI_AGX_SUBMISSION_OWNER_PREPARED ||
                fence->published)
                return AGXW_COMPLETION_ERR_OWNER;
        } else if (action->kind ==
                       NTASI_AGX_EVENT_COMPLETION_ACTION_SUCCESS ||
                   action->kind ==
                       NTASI_AGX_EVENT_COMPLETION_ACTION_FAILURE) {
            if (owner->state != NTASI_AGX_SUBMISSION_OWNER_ARMED ||
                !fence->published)
                return AGXW_COMPLETION_ERR_OWNER;
        } else {
            return AGXW_COMPLETION_ERR_EVENT;
        }
    }
    return AGXW_COMPLETION_OK;
}

int agxw_completion_event_prepare(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    const struct ntasi_agx_queue_store *queues,
    const struct agxw_completion_store *store,
    struct agxw_completion_transaction *transaction)
{
    struct agxw_completion_transaction next;
    int rc;

    if (version == NULL || live == NULL || queues == NULL || store == NULL ||
        transaction == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (transaction->state != AGXW_COMPLETION_TRANSACTION_EMPTY)
        return AGXW_COMPLETION_ERR_STATE;
    memset(&next, 0, sizeof(next));
    rc = ntasi_agx_event_drain_prepare(version, live, &next.drain);
    if (rc == NTASI_AGX_EVENT_DRAIN_ERR_EMPTY)
        return AGXW_COMPLETION_EMPTY;
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return AGXW_COMPLETION_ERR_EVENT;
    rc = ntasi_agx_event_drain_interpret(version, live, &next.drain);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK) {
        (void)ntasi_agx_event_drain_abort(&next.drain);
        return AGXW_COMPLETION_ERR_EVENT;
    }
    rc = ntasi_agx_event_completion_prepare(
        &next.drain, queues, &store->owners, &next.completion);
    if (rc != NTASI_AGX_EVENT_COMPLETION_OK) {
        (void)ntasi_agx_event_drain_abort(&next.drain);
        return AGXW_COMPLETION_ERR_EVENT;
    }
    rc = validate_completion_actions(store, &next.completion);
    if (rc != AGXW_COMPLETION_OK) {
        (void)ntasi_agx_event_completion_abort(&next.completion);
        (void)ntasi_agx_event_drain_abort(&next.drain);
        return rc;
    }
    next.state = AGXW_COMPLETION_TRANSACTION_PREPARED;
    *transaction = next;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_event_apply(
    const struct ntasi_agx_ver *version,
    struct ntasi_agx_event_channel_live *live,
    struct ntasi_agx_queue_store *queues,
    struct agxw_completion_store *store,
    struct agxw_completion_transaction *transaction)
{
    uint32_t i;
    int rc;

    if (version == NULL || live == NULL || queues == NULL || store == NULL ||
        transaction == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (transaction->state != AGXW_COMPLETION_TRANSACTION_PREPARED)
        return transaction->state == AGXW_COMPLETION_TRANSACTION_POISONED ?
                   AGXW_COMPLETION_ERR_POISONED :
                   AGXW_COMPLETION_ERR_STATE;
    rc = validate_completion_actions(store, &transaction->completion);
    if (rc != AGXW_COMPLETION_OK)
        return rc;
    rc = ntasi_agx_event_completion_apply(
        &transaction->drain, queues, &store->owners,
        &transaction->completion);
    if (rc != NTASI_AGX_EVENT_COMPLETION_OK) {
        transaction->state = AGXW_COMPLETION_TRANSACTION_POISONED;
        return AGXW_COMPLETION_ERR_POISONED;
    }
    for (i = 0; i < transaction->completion.action_count; i++) {
        const struct ntasi_agx_event_completion_action *action =
            &transaction->completion.actions[i];

        if (action->kind == NTASI_AGX_EVENT_COMPLETION_ACTION_ABORT)
            memset(&store->fences[action->owner_slot], 0,
                   sizeof(store->fences[action->owner_slot]));
    }
    rc = ntasi_agx_event_drain_advance(version, live, &transaction->drain);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK) {
        transaction->state = AGXW_COMPLETION_TRANSACTION_POISONED;
        return AGXW_COMPLETION_ERR_POISONED;
    }
    rc = ntasi_agx_event_drain_commit(&transaction->drain);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK) {
        transaction->state = AGXW_COMPLETION_TRANSACTION_POISONED;
        return AGXW_COMPLETION_ERR_POISONED;
    }
    memset(transaction, 0, sizeof(*transaction));
    return AGXW_COMPLETION_OK;
}

int agxw_completion_event_abort(
    struct agxw_completion_transaction *transaction)
{
    int completion_rc;
    int drain_rc;

    if (transaction == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (transaction->state != AGXW_COMPLETION_TRANSACTION_PREPARED)
        return transaction->state == AGXW_COMPLETION_TRANSACTION_POISONED ?
                   AGXW_COMPLETION_ERR_POISONED :
                   AGXW_COMPLETION_ERR_STATE;
    completion_rc = ntasi_agx_event_completion_abort(
        &transaction->completion);
    drain_rc = ntasi_agx_event_drain_abort(&transaction->drain);
    if (completion_rc != NTASI_AGX_EVENT_COMPLETION_OK ||
        drain_rc != NTASI_AGX_EVENT_DRAIN_OK) {
        transaction->state = AGXW_COMPLETION_TRANSACTION_POISONED;
        return AGXW_COMPLETION_ERR_POISONED;
    }
    memset(transaction, 0, sizeof(*transaction));
    return AGXW_COMPLETION_OK;
}

int agxw_completion_notification_begin(
    struct ntasi_agx_queue_store *queues,
    struct agxw_completion_store *store,
    struct agxw_completion_notification *notification)
{
    struct ntasi_agx_queue_outcome outcome;
    struct agxw_completion_notification next;
    struct agxw_completion_fence_owner *fence;
    const struct ntasi_agx_submission_owner_record *owner;
    uint32_t slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    int rc;

    if (queues == NULL || store == NULL || notification == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    memset(&outcome, 0, sizeof(outcome));
    rc = ntasi_agx_queue_peek_outcome(queues, &outcome);
    if (rc == NTASI_AGX_QUEUE_ERR_NOT_FOUND)
        return AGXW_COMPLETION_EMPTY;
    if (rc != NTASI_AGX_QUEUE_OK)
        return AGXW_COMPLETION_ERR_QUEUE;
    rc = ntasi_agx_submission_owner_mark_outcome(
        &store->owners, outcome.token, outcome.queue_id,
        outcome.queue_generation, outcome.succeeded, outcome.fault, &slot);
    if (rc != NTASI_AGX_SUBMISSION_OWNER_OK ||
        slot >= NTASI_AGX_SUBMISSION_OWNER_MAX)
        return AGXW_COMPLETION_ERR_OWNER;
    fence = &store->fences[slot];
    owner = &store->owners.records[slot];
    if (!fence_matches(fence, outcome.token, outcome.queue_id,
                       outcome.queue_generation) ||
        !fence->published || fence->notification_in_progress ||
        owner->state != NTASI_AGX_SUBMISSION_OWNER_TERMINAL ||
        owner->succeeded != outcome.succeeded ||
        owner->fault != outcome.fault)
        return AGXW_COMPLETION_ERR_OWNER;
    memset(&next, 0, sizeof(next));
    next.token = outcome.token;
    next.queue_id = outcome.queue_id;
    next.queue_generation = outcome.queue_generation;
    next.submission_fence_id = fence->submission_fence_id;
    next.owner_slot = slot;
    next.succeeded = outcome.succeeded;
    next.fault = outcome.fault;
    fence->notification_in_progress = true;
    *notification = next;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_notification_cancel(
    struct agxw_completion_store *store,
    const struct agxw_completion_notification *notification)
{
    struct agxw_completion_fence_owner *fence;

    if (store == NULL || notification == NULL ||
        notification->owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        notification->token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    fence = &store->fences[notification->owner_slot];
    if (!notification_matches(fence, notification) ||
        !fence->published || !fence->notification_in_progress)
        return AGXW_COMPLETION_ERR_STATE;
    fence->notification_in_progress = false;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_notification_commit(
    struct ntasi_agx_queue_store *queues,
    struct agxw_completion_store *store,
    const struct agxw_completion_notification *notification)
{
    struct ntasi_agx_queue_outcome outcome;
    struct ntasi_agx_queue_outcome taken;
    struct agxw_completion_fence_owner *fence;
    const struct ntasi_agx_submission_owner_record *owner;
    int rc;

    if (queues == NULL || store == NULL || notification == NULL ||
        notification->owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        notification->token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    fence = &store->fences[notification->owner_slot];
    owner = &store->owners.records[notification->owner_slot];
    if (!notification_matches(fence, notification) ||
        !fence->published || !fence->notification_in_progress ||
        owner->state != NTASI_AGX_SUBMISSION_OWNER_TERMINAL ||
        owner->succeeded != notification->succeeded ||
        owner->fault != notification->fault)
        return AGXW_COMPLETION_ERR_STATE;
    memset(&outcome, 0, sizeof(outcome));
    rc = ntasi_agx_queue_peek_outcome(queues, &outcome);
    if (rc != NTASI_AGX_QUEUE_OK || outcome.token != notification->token ||
        outcome.queue_id != notification->queue_id ||
        outcome.queue_generation != notification->queue_generation ||
        outcome.succeeded != notification->succeeded ||
        outcome.fault != notification->fault)
        return AGXW_COMPLETION_ERR_QUEUE;
    memset(&taken, 0, sizeof(taken));
    rc = ntasi_agx_queue_take_outcome(queues, &taken);
    if (rc != NTASI_AGX_QUEUE_OK || taken.token != notification->token)
        return AGXW_COMPLETION_ERR_QUEUE;
    rc = ntasi_agx_submission_owner_release_terminal(
        &store->owners, notification->owner_slot, notification->token);
    if (rc != NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_POISONED;
    memset(fence, 0, sizeof(*fence));
    return AGXW_COMPLETION_OK;
}
