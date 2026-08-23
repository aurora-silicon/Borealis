/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXKMD_ASYNC_SUBMIT_H
#define AGXKMD_ASYNC_SUBMIT_H

#include "../../cores/agx-async-sync-core/agx_async_sync.h"
#include "../../cores/kmd-syncobj-core/kmd_syncobj.h"
#include "../../cores/kmd-uapi-core/kmd_uapi.h"

#define AGXKMD_ASYNC_MAX_IDENTITIES NTASI_AGX_ASYNC_MAX_OUTPUTS

enum agxkmd_async_status {
    AGXKMD_ASYNC_OK = 0,
    AGXKMD_ASYNC_ERR_ARGUMENT = -1,
    AGXKMD_ASYNC_ERR_NOT_FOUND = -2,
    AGXKMD_ASYNC_ERR_NO_SPACE = -3,
    AGXKMD_ASYNC_ERR_STATE = -4,
    AGXKMD_ASYNC_ERR_STALE = -5,
    AGXKMD_ASYNC_ERR_BUSY = -6,
};

struct agxkmd_async_identity {
    bool in_use;
    bool external_wait;
    enum ntasi_kmd_syncobj_kind kind;
    uint32_t handle;
    uint64_t point;
    uint64_t key;
};

struct agxkmd_async_bridge {
    struct agxkmd_async_identity identities[AGXKMD_ASYNC_MAX_IDENTITIES];
    uint64_t next_key;
};

struct agxkmd_async_accept_result {
    uint64_t submission_token;
    uint64_t completion_fence_token;
    uint64_t superseded_wait_tokens[NTASI_AGX_ASYNC_MAX_SYNCS];
    uint32_t superseded_wait_count;
    bool enqueue_passive_worker;
};

void agxkmd_async_bridge_init(struct agxkmd_async_bridge *bridge);

/* Binary syncobjs have one replaceable current payload.  While a GPU
 * submission owns that payload, SIGNAL, RESET, transfer-to, and another GPU
 * output would otherwise change which fence the handle names underneath the
 * in-flight submission.  Callers serialize this preflight with the syncobj
 * and async stores and must reject BUSY before performing such a mutation. */
int agxkmd_async_binary_mutation_preflight(
    const struct ntasi_kmd_syncobj_store *syncobjs, uint32_t handle);

/* RESET consumes the handle's current binary payload after a submission has
 * already retained it.  Unlike signal/transfer-to/re-output, it is therefore
 * legal while submission_refs is non-zero: the async fence token preserves
 * the old payload and kmd-syncobj marks it detached from the replacement. */
int agxkmd_async_binary_reset_preflight(
    const struct ntasi_kmd_syncobj_store *syncobjs, uint32_t handle);

/* Safe direct BINARY SIGNAL operation.  This performs the BUSY preflight,
 * detaches the old async payload, and only then signals the syncobj.  Captured
 * references to the replaced payload stay valid but are not signaled by this
 * operation. A later generic refresh is safe when needed for transfer-edge
 * propagation because this helper has already removed the replaced identity;
 * refresh must never be used instead of this helper for direct SIGNAL. */
int agxkmd_async_binary_signal_replace(
    struct agxkmd_async_bridge *bridge,
    struct ntasi_agx_async_fence_store *fences,
    struct ntasi_kmd_syncobj_store *syncobjs, uint32_t handle);

/* Caller serializes both stores. Input payloads are captured first. Output
 * syncobjs are then atomically materialized/retained in the KMD sync store
 * and published as async completion bindings before success is returned. */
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
    struct agxkmd_async_accept_result *out_result);

/* Re-evaluate imported/timeline/terminal GPU payloads after sync-store
 * mutation. Direct BINARY SIGNAL must first use binary_signal_replace(); once
 * the old identity is detached, refresh may propagate other affected edges. */
int agxkmd_async_refresh(
    struct agxkmd_async_bridge *bridge,
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences,
    const struct ntasi_kmd_syncobj_store *syncobjs,
    bool *out_enqueue_passive_worker);

/* RESET/destroy detach the current handle payload without invalidating
 * tokens already captured by persistent submissions. */
int agxkmd_async_forget_handle(
    struct agxkmd_async_bridge *bridge,
    struct ntasi_agx_async_fence_store *fences, uint32_t handle);

/* Terminal completion also releases any wait-before-submit placeholder that
 * the accepted output superseded. */
int agxkmd_async_signal_superseded(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences,
    struct agxkmd_async_accept_result *result,
    bool *out_enqueue_passive_worker);

#endif
