/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxkmd_async_submit.h"

#include <string.h>

static enum ntasi_kmd_syncobj_kind sync_kind(
    const struct ntasi_kmd_uapi_sync *sync)
{
    return sync->sync_type == NTASI_KMD_UAPI_SYNC_SYNCOBJ ?
               NTASI_KMD_SYNCOBJ_BINARY :
               NTASI_KMD_SYNCOBJ_TIMELINE;
}

static int map_async_status(int rc)
{
    switch (rc) {
    case NTASI_AGX_ASYNC_OK:
        return AGXKMD_ASYNC_OK;
    case NTASI_AGX_ASYNC_ERR_ARGUMENT:
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    case NTASI_AGX_ASYNC_ERR_NOT_FOUND:
        return AGXKMD_ASYNC_ERR_NOT_FOUND;
    case NTASI_AGX_ASYNC_ERR_NO_SPACE:
        return AGXKMD_ASYNC_ERR_NO_SPACE;
    case NTASI_AGX_ASYNC_ERR_STALE:
        return AGXKMD_ASYNC_ERR_STALE;
    case NTASI_AGX_ASYNC_ERR_BUSY:
        return AGXKMD_ASYNC_ERR_BUSY;
    default:
        return AGXKMD_ASYNC_ERR_STATE;
    }
}

static int map_sync_status(int rc)
{
    switch (rc) {
    case NTASI_KMD_SYNCOBJ_OK:
        return AGXKMD_ASYNC_OK;
    case NTASI_KMD_SYNCOBJ_ERR_ARGUMENT:
    case NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND:
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    case NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND:
        return AGXKMD_ASYNC_ERR_NOT_FOUND;
    case NTASI_KMD_SYNCOBJ_ERR_NO_SPACE:
        return AGXKMD_ASYNC_ERR_NO_SPACE;
    case NTASI_KMD_SYNCOBJ_ERR_BUSY:
        return AGXKMD_ASYNC_ERR_BUSY;
    default:
        return AGXKMD_ASYNC_ERR_STATE;
    }
}

static struct agxkmd_async_identity *find_identity(
    struct agxkmd_async_bridge *bridge, enum ntasi_kmd_syncobj_kind kind,
    uint32_t handle, uint64_t point)
{
    uint32_t i;

    for (i = 0; i < AGXKMD_ASYNC_MAX_IDENTITIES; i++) {
        struct agxkmd_async_identity *identity = &bridge->identities[i];

        if (identity->in_use && identity->kind == kind &&
            identity->handle == handle && identity->point == point)
            return identity;
    }
    return NULL;
}

static struct agxkmd_async_identity *get_identity(
    struct agxkmd_async_bridge *bridge, enum ntasi_kmd_syncobj_kind kind,
    uint32_t handle, uint64_t point, bool *out_created)
{
    struct agxkmd_async_identity *identity;
    uint32_t i;

    if (out_created != NULL)
        *out_created = false;
    identity = find_identity(bridge, kind, handle, point);
    if (identity != NULL)
        return identity;
    if (bridge->next_key == 0)
        return NULL;
    for (i = 0; i < AGXKMD_ASYNC_MAX_IDENTITIES; i++) {
        identity = &bridge->identities[i];
        if (identity->in_use)
            continue;
        memset(identity, 0, sizeof(*identity));
        identity->in_use = true;
        identity->kind = kind;
        identity->handle = handle;
        identity->point = point;
        identity->key = bridge->next_key++;
        if (out_created != NULL)
            *out_created = true;
        return identity;
    }
    return NULL;
}

static bool valid_sync(const struct ntasi_kmd_uapi_sync *sync)
{
    return sync != NULL && sync->handle != 0 &&
           (sync->sync_type == NTASI_KMD_UAPI_SYNC_SYNCOBJ ||
            sync->sync_type == NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ) &&
           (sync->sync_type != NTASI_KMD_UAPI_SYNC_SYNCOBJ ||
            sync->timeline_value == 0);
}

static void release_tokens(struct ntasi_agx_async_fence_store *fences,
                           uint64_t *tokens, uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++)
        (void)ntasi_agx_async_fence_release(fences, tokens[i]);
}

void agxkmd_async_bridge_init(struct agxkmd_async_bridge *bridge)
{
    if (bridge == NULL)
        return;
    memset(bridge, 0, sizeof(*bridge));
    bridge->next_key = 1;
}

int agxkmd_async_binary_mutation_preflight(
    const struct ntasi_kmd_syncobj_store *syncobjs, uint32_t handle)
{
    const struct ntasi_kmd_syncobj_object_state *object;

    if (syncobjs == NULL || handle == 0 ||
        handle > NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    object = &syncobjs->objects[handle - 1u];
    if (!object->in_use)
        return AGXKMD_ASYNC_ERR_NOT_FOUND;
    if (object->kind != NTASI_KMD_SYNCOBJ_UNTYPED &&
        object->kind != NTASI_KMD_SYNCOBJ_BINARY)
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    if (object->submission_refs != 0)
        return AGXKMD_ASYNC_ERR_BUSY;
    return AGXKMD_ASYNC_OK;
}

int agxkmd_async_binary_reset_preflight(
    const struct ntasi_kmd_syncobj_store *syncobjs, uint32_t handle)
{
    const struct ntasi_kmd_syncobj_object_state *object;

    if (syncobjs == NULL || handle == 0 ||
        handle > NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    object = &syncobjs->objects[handle - 1u];
    if (!object->in_use)
        return AGXKMD_ASYNC_ERR_NOT_FOUND;
    if (object->kind != NTASI_KMD_SYNCOBJ_UNTYPED &&
        object->kind != NTASI_KMD_SYNCOBJ_BINARY)
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    return AGXKMD_ASYNC_OK;
}

int agxkmd_async_binary_signal_replace(
    struct agxkmd_async_bridge *bridge,
    struct ntasi_agx_async_fence_store *fences,
    struct ntasi_kmd_syncobj_store *syncobjs, uint32_t handle)
{
    int rc;

    if (bridge == NULL || fences == NULL)
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    rc = agxkmd_async_binary_mutation_preflight(syncobjs, handle);
    if (rc != AGXKMD_ASYNC_OK)
        return rc;

    /* With both stores serialized, the preflight proves syncobj_signal()
     * cannot fail: the object exists and is UNTYPED/BINARY.  Unbind first so
     * an internal async-store failure leaves the syncobj itself unchanged. */
    rc = agxkmd_async_forget_handle(bridge, fences, handle);
    if (rc != AGXKMD_ASYNC_OK)
        return rc;
    return map_sync_status(ntasi_kmd_syncobj_signal(syncobjs, handle));
}

int agxkmd_async_accept_uapi(
    struct agxkmd_async_bridge *bridge,
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences,
    struct ntasi_kmd_syncobj_store *syncobjs,
    uint32_t queue_id, uint32_t queue_generation,
    uint64_t owner_cookie, uintptr_t context_cookie,
    const struct ntasi_kmd_uapi_sync *syncs,
    uint32_t input_count, uint32_t output_count,
    struct ntasi_kmd_syncobj_output_transaction *output_transaction_scratch,
    struct agxkmd_async_accept_result *out_result)
{
    struct ntasi_agx_async_submit submit;
    struct ntasi_kmd_syncobj_output outputs[NTASI_AGX_ASYNC_MAX_SYNCS];
    struct agxkmd_async_identity *output_identities[NTASI_AGX_ASYNC_MAX_SYNCS];
    struct agxkmd_async_identity *created_identities[
        NTASI_AGX_ASYNC_MAX_SYNCS * 2u];
    uint64_t input_tokens[NTASI_AGX_ASYNC_MAX_SYNCS];
    uint64_t output_keys[NTASI_AGX_ASYNC_MAX_SYNCS];
    uint64_t aliases[NTASI_AGX_ASYNC_MAX_SYNCS];
    uint32_t input_token_count = 0;
    uint32_t alias_count = 0;
    uint32_t created_identity_count = 0;
    uint64_t bridge_next_key_before;
    uint64_t fences_next_token_before;
    uint32_t i;
    bool output_applied = false;
    int rc;

    if (bridge == NULL || scheduler == NULL || fences == NULL ||
        syncobjs == NULL || out_result == NULL || context_cookie == 0 ||
        input_count > NTASI_AGX_ASYNC_MAX_SYNCS ||
        output_count > NTASI_AGX_ASYNC_MAX_SYNCS ||
        (input_count + output_count != 0 && syncs == NULL) ||
        (output_count != 0 && output_transaction_scratch == NULL))
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    memset(out_result, 0, sizeof(*out_result));
    memset(&submit, 0, sizeof(submit));
    bridge_next_key_before = bridge->next_key;
    fences_next_token_before = fences->next_token;

    for (i = 0; i < input_count; i++) {
        const struct ntasi_kmd_uapi_sync *source = &syncs[i];
        struct agxkmd_async_identity *identity;
        enum ntasi_kmd_syncobj_kind kind;
        bool created = false;
        bool signaled;

        if (!valid_sync(source)) {
            rc = AGXKMD_ASYNC_ERR_ARGUMENT;
            goto fail;
        }
        kind = sync_kind(source);
        rc = ntasi_kmd_syncobj_is_signaled(
            syncobjs, kind, source->handle, source->timeline_value,
            &signaled);
        if (rc != NTASI_KMD_SYNCOBJ_OK) {
            rc = map_sync_status(rc);
            goto fail;
        }
        identity = find_identity(
            bridge, kind, source->handle, source->timeline_value);
        /* A binary binding names its current payload and therefore wins
         * over the syncobj's previous signaled bit. An unsignaled binary
         * handle without such a binding has no fence payload to retain: it
         * is invalid, rather than a wait-before-submit placeholder. Timeline
         * future points intentionally retain that placeholder behavior. */
        if (kind == NTASI_KMD_SYNCOBJ_BINARY && identity != NULL) {
            rc = ntasi_agx_async_output_snapshot(
                fences, identity->key, &input_tokens[input_token_count]);
            if (rc == NTASI_AGX_ASYNC_ERR_NOT_FOUND) {
                rc = AGXKMD_ASYNC_ERR_ARGUMENT;
                goto fail;
            }
        } else if (signaled) {
            rc = ntasi_agx_async_fence_create(
                fences, true, &input_tokens[input_token_count]);
        } else if (kind == NTASI_KMD_SYNCOBJ_BINARY) {
            rc = AGXKMD_ASYNC_ERR_ARGUMENT;
            goto fail;
        } else if (identity != NULL) {
            rc = ntasi_agx_async_output_snapshot(
                fences, identity->key, &input_tokens[input_token_count]);
        } else {
            uint64_t imported_token;

            identity = get_identity(
                bridge, kind, source->handle, source->timeline_value,
                &created);
            if (identity == NULL) {
                rc = NTASI_AGX_ASYNC_ERR_NO_SPACE;
                goto fail_async;
            }
            if (created)
                created_identities[created_identity_count++] = identity;
            rc = ntasi_agx_async_fence_create(
                fences, false, &imported_token);
            if (rc != NTASI_AGX_ASYNC_OK)
                goto fail_async;
            rc = ntasi_agx_async_output_bind(
                fences, identity->key, imported_token);
            (void)ntasi_agx_async_fence_release(fences, imported_token);
            if (rc != NTASI_AGX_ASYNC_OK)
                goto fail_async;
            identity->external_wait = true;
            rc = ntasi_agx_async_output_snapshot(
                fences, identity->key, &input_tokens[input_token_count]);
        }
        if (rc != NTASI_AGX_ASYNC_OK)
            goto fail_async;
        input_token_count++;
    }

    for (i = 0; i < output_count; i++) {
        const struct ntasi_kmd_uapi_sync *source = &syncs[input_count + i];
        struct agxkmd_async_identity *identity;
        enum ntasi_kmd_syncobj_kind kind;
        bool created = false;

        if (!valid_sync(source)) {
            rc = AGXKMD_ASYNC_ERR_ARGUMENT;
            goto fail;
        }
        kind = sync_kind(source);
        if (kind == NTASI_KMD_SYNCOBJ_BINARY) {
            uint32_t j;

            rc = agxkmd_async_binary_mutation_preflight(
                syncobjs, source->handle);
            if (rc != AGXKMD_ASYNC_OK)
                goto fail;
            /* output_prepare() deliberately coalesces duplicate handles for
             * timeline max-point semantics. A binary handle has only one
             * replaceable payload, so listing it twice is ambiguous and must
             * be rejected before any bridge/store mutation. */
            for (j = 0; j < i; j++) {
                if (outputs[j].kind == NTASI_KMD_SYNCOBJ_BINARY &&
                    outputs[j].handle == source->handle) {
                    rc = AGXKMD_ASYNC_ERR_ARGUMENT;
                    goto fail;
                }
            }
        }
        identity = get_identity(
            bridge, kind, source->handle, source->timeline_value, &created);
        if (identity == NULL) {
            rc = AGXKMD_ASYNC_ERR_NO_SPACE;
            goto fail;
        }
        if (created)
            created_identities[created_identity_count++] = identity;
        output_identities[i] = identity;
        output_keys[i] = identity->key;
        outputs[i].kind = kind;
        outputs[i].handle = source->handle;
        outputs[i].point = source->timeline_value;
        if (identity->external_wait) {
            uint32_t j;
            bool duplicate = false;

            for (j = 0; j < i; j++)
                if (output_identities[j] == identity)
                    duplicate = true;
            if (!duplicate) {
                rc = ntasi_agx_async_output_snapshot(
                    fences, identity->key, &aliases[alias_count]);
                if (rc != NTASI_AGX_ASYNC_OK)
                    goto fail_async;
                alias_count++;
            }
        }
    }

    if (output_count != 0) {
        rc = ntasi_kmd_syncobj_output_prepare(
            syncobjs, outputs, output_count, output_transaction_scratch);
        if (rc != NTASI_KMD_SYNCOBJ_OK) {
            rc = map_sync_status(rc);
            goto fail;
        }
        rc = ntasi_kmd_syncobj_output_apply(
            syncobjs, output_transaction_scratch);
        if (rc != NTASI_KMD_SYNCOBJ_OK) {
            (void)ntasi_kmd_syncobj_output_abort(output_transaction_scratch);
            rc = map_sync_status(rc);
            goto fail;
        }
        output_applied = true;
    }

    submit.queue_id = queue_id;
    submit.queue_generation = queue_generation;
    submit.owner_cookie = owner_cookie;
    submit.context_cookie = context_cookie;
    submit.input_fence_tokens = input_count != 0 ? input_tokens : NULL;
    submit.input_count = input_count;
    submit.output_keys = output_count != 0 ? output_keys : NULL;
    submit.output_count = output_count;
    rc = ntasi_agx_async_accept(
        scheduler, fences, &submit, &out_result->submission_token,
        &out_result->completion_fence_token,
        &out_result->enqueue_passive_worker);
    if (rc != NTASI_AGX_ASYNC_OK) {
        if (output_applied) {
            (void)ntasi_kmd_syncobj_output_rollback(
                syncobjs, output_transaction_scratch);
            (void)ntasi_kmd_syncobj_output_abort(output_transaction_scratch);
        }
        goto fail_async;
    }
    if (output_applied)
        (void)ntasi_kmd_syncobj_output_commit(output_transaction_scratch);
    for (i = 0; i < output_count; i++)
        output_identities[i]->external_wait = false;
    release_tokens(fences, input_tokens, input_token_count);
    for (i = 0; i < alias_count; i++)
        out_result->superseded_wait_tokens[i] = aliases[i];
    out_result->superseded_wait_count = alias_count;
    return AGXKMD_ASYNC_OK;

fail_async:
    rc = map_async_status(rc);
fail:
    release_tokens(fences, aliases, alias_count);
    release_tokens(fences, input_tokens, input_token_count);
    while (created_identity_count != 0) {
        struct agxkmd_async_identity *identity =
            created_identities[--created_identity_count];

        (void)ntasi_agx_async_output_unbind(fences, identity->key);
        memset(identity, 0, sizeof(*identity));
    }
    bridge->next_key = bridge_next_key_before;
    fences->next_token = fences_next_token_before;
    return rc;
}

int agxkmd_async_refresh(
    struct agxkmd_async_bridge *bridge,
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences,
    const struct ntasi_kmd_syncobj_store *syncobjs,
    bool *out_enqueue_passive_worker)
{
    uint32_t i;
    bool enqueue = false;

    if (bridge == NULL || scheduler == NULL || fences == NULL ||
        syncobjs == NULL || out_enqueue_passive_worker == NULL)
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    for (i = 0; i < AGXKMD_ASYNC_MAX_IDENTITIES; i++) {
        struct agxkmd_async_identity *identity = &bridge->identities[i];
        uint64_t token;
        bool signaled;
        bool wake;
        int rc;

        if (!identity->in_use)
            continue;
        rc = ntasi_kmd_syncobj_is_signaled(
            syncobjs, identity->kind, identity->handle, identity->point,
            &signaled);
        if (rc == NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND)
            continue;
        if (rc != NTASI_KMD_SYNCOBJ_OK)
            return map_sync_status(rc);
        if (!signaled)
            continue;
        rc = ntasi_agx_async_output_query(
            fences, identity->key, &token, &wake);
        if (rc == NTASI_AGX_ASYNC_ERR_NOT_FOUND) {
            /* Timeline consumers consult the scalar signaled point before
             * looking up an identity.  Once that point is signaled, a missing
             * binding therefore makes this bridge entry pure stale metadata.
             * Binary payloads are different: RESET/reuse semantics require
             * their current identity to survive until explicit replacement. */
            if (identity->kind == NTASI_KMD_SYNCOBJ_TIMELINE)
                memset(identity, 0, sizeof(*identity));
            continue;
        }
        if (rc != NTASI_AGX_ASYNC_OK)
            return map_async_status(rc);
        rc = ntasi_agx_async_signal(scheduler, fences, token, &wake);
        if (rc != NTASI_AGX_ASYNC_OK)
            return map_async_status(rc);
        if (wake)
            enqueue = true;
        if (identity->kind == NTASI_KMD_SYNCOBJ_TIMELINE) {
            /* A captured input owns its own immutable fence-token reference.
             * Drop only the bridge binding after signaling it; future waits
             * use syncobj.signaled_point and no longer need this exact point.
             * This prevents a long-lived timeline from exhausting the fixed
             * 256-entry identity/output tables. */
            rc = ntasi_agx_async_output_unbind(fences, identity->key);
            if (rc != NTASI_AGX_ASYNC_OK &&
                rc != NTASI_AGX_ASYNC_ERR_NOT_FOUND)
                return map_async_status(rc);
            memset(identity, 0, sizeof(*identity));
        } else {
            identity->external_wait = false;
        }
    }
    *out_enqueue_passive_worker = enqueue;
    return AGXKMD_ASYNC_OK;
}

int agxkmd_async_forget_handle(
    struct agxkmd_async_bridge *bridge,
    struct ntasi_agx_async_fence_store *fences, uint32_t handle)
{
    uint32_t i;

    if (bridge == NULL || fences == NULL || handle == 0)
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    for (i = 0; i < AGXKMD_ASYNC_MAX_IDENTITIES; i++) {
        struct agxkmd_async_identity *identity = &bridge->identities[i];
        int rc;

        if (!identity->in_use || identity->handle != handle)
            continue;
        rc = ntasi_agx_async_output_unbind(fences, identity->key);
        if (rc != NTASI_AGX_ASYNC_OK &&
            rc != NTASI_AGX_ASYNC_ERR_NOT_FOUND)
            return map_async_status(rc);
        memset(identity, 0, sizeof(*identity));
    }
    return AGXKMD_ASYNC_OK;
}

int agxkmd_async_signal_superseded(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences,
    struct agxkmd_async_accept_result *result,
    bool *out_enqueue_passive_worker)
{
    uint32_t i;
    bool enqueue = false;

    if (scheduler == NULL || fences == NULL || result == NULL ||
        out_enqueue_passive_worker == NULL ||
        result->superseded_wait_count > NTASI_AGX_ASYNC_MAX_SYNCS)
        return AGXKMD_ASYNC_ERR_ARGUMENT;
    for (i = 0; i < result->superseded_wait_count; i++) {
        bool wake;
        int rc = ntasi_agx_async_signal(
            scheduler, fences, result->superseded_wait_tokens[i], &wake);

        if (rc != NTASI_AGX_ASYNC_OK)
            return map_async_status(rc);
        if (wake)
            enqueue = true;
        rc = ntasi_agx_async_fence_release(
            fences, result->superseded_wait_tokens[i]);
        if (rc != NTASI_AGX_ASYNC_OK)
            return map_async_status(rc);
        result->superseded_wait_tokens[i] = 0;
    }
    result->superseded_wait_count = 0;
    *out_enqueue_passive_worker = enqueue;
    return AGXKMD_ASYNC_OK;
}
