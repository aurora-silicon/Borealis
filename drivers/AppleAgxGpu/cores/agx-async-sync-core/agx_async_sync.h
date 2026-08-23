/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_ASYNC_SYNC_H
#define NTASI_AGX_ASYNC_SYNC_H

/*
 * Allocation-free model for the asynchronous half of SUBMIT.
 *
 * Fence tokens name immutable fence payloads, not mutable userspace handles.
 * Output replacement changes a binding to a new token while submissions that
 * captured the old token keep it alive through an ordinary reference.  The
 * scheduler copies the complete dependency/output identity set and a platform
 * context cookie before accept returns, so it never depends on request memory.
 *
 * This core has no locks, threads, callbacks, allocation, WDF, or hardware.
 * Its caller supplies serialization and calls worker_take() only at a level
 * where persistent submission work may block or allocate.
 */

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AGX_ASYNC_MAX_FENCES       256u
#define NTASI_AGX_ASYNC_MAX_OUTPUTS      256u
#define NTASI_AGX_ASYNC_MAX_QUEUES       256u
#define NTASI_AGX_ASYNC_MAX_SUBMISSIONS  256u
#define NTASI_AGX_ASYNC_MAX_SYNCS        64u
#define NTASI_AGX_ASYNC_NO_SLOT          UINT32_MAX

enum ntasi_agx_async_status {
    NTASI_AGX_ASYNC_OK = 0,
    NTASI_AGX_ASYNC_ERR_ARGUMENT = -1,
    NTASI_AGX_ASYNC_ERR_NOT_FOUND = -2,
    NTASI_AGX_ASYNC_ERR_NO_SPACE = -3,
    NTASI_AGX_ASYNC_ERR_STATE = -4,
    NTASI_AGX_ASYNC_ERR_STALE = -5,
    NTASI_AGX_ASYNC_ERR_BUSY = -6,
};

enum ntasi_agx_async_submission_state {
    NTASI_AGX_ASYNC_SUBMISSION_FREE = 0,
    NTASI_AGX_ASYNC_SUBMISSION_WAITING = 1,
    NTASI_AGX_ASYNC_SUBMISSION_READY = 2,
    NTASI_AGX_ASYNC_SUBMISSION_WORKER = 3,
    NTASI_AGX_ASYNC_SUBMISSION_IN_FLIGHT = 4,
};

struct ntasi_agx_async_fence {
    bool in_use;
    bool signaled;
    uint64_t token;
    uint32_t refs;
};

/* An output key is an opaque syncobj-payload identity chosen by the adapter.
 * For example, a binary handle or a packed (timeline handle, point) key. */
struct ntasi_agx_async_output_binding {
    bool in_use;
    uint64_t key;
    uint64_t fence_token;
};

struct ntasi_agx_async_fence_store {
    struct ntasi_agx_async_fence fences[NTASI_AGX_ASYNC_MAX_FENCES];
    struct ntasi_agx_async_output_binding outputs[NTASI_AGX_ASYNC_MAX_OUTPUTS];
    uint64_t next_token;
};

struct ntasi_agx_async_submit {
    uint32_t queue_id;
    uint32_t queue_generation;
    uint64_t owner_cookie;
    uintptr_t context_cookie;
    const uint64_t *input_fence_tokens;
    uint32_t input_count;
    const uint64_t *output_keys;
    uint32_t output_count;
};

struct ntasi_agx_async_submission {
    enum ntasi_agx_async_submission_state state;
    uint64_t token;
    uint64_t owner_cookie;
    uintptr_t context_cookie;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint32_t previous;
    uint32_t next;
    uint32_t input_count;
    uint32_t output_count;
    uint64_t pending_mask;
    uint64_t completion_fence_token;
    uint64_t input_fence_tokens[NTASI_AGX_ASYNC_MAX_SYNCS];
    uint64_t output_keys[NTASI_AGX_ASYNC_MAX_SYNCS];
};

struct ntasi_agx_async_queue {
    bool open;
    bool worker_pending;
    uint32_t generation;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
};

struct ntasi_agx_async_scheduler {
    struct ntasi_agx_async_queue queues[NTASI_AGX_ASYNC_MAX_QUEUES];
    struct ntasi_agx_async_submission
        submissions[NTASI_AGX_ASYNC_MAX_SUBMISSIONS];
    uint64_t next_submission_token;
};

struct ntasi_agx_async_ready {
    uint64_t submission_token;
    uint64_t owner_cookie;
    uintptr_t context_cookie;
    uint64_t completion_fence_token;
    uint32_t queue_id;
    uint32_t queue_generation;
};

struct ntasi_agx_async_terminal {
    uint64_t submission_token;
    uintptr_t context_cookie;
    uint64_t completion_fence_token;
    bool enqueue_passive_worker;
};

void ntasi_agx_async_fence_store_init(
    struct ntasi_agx_async_fence_store *store);
int ntasi_agx_async_fence_create(
    struct ntasi_agx_async_fence_store *store, bool signaled,
    uint64_t *out_token);
int ntasi_agx_async_fence_retain(
    struct ntasi_agx_async_fence_store *store, uint64_t token);
int ntasi_agx_async_fence_release(
    struct ntasi_agx_async_fence_store *store, uint64_t token);
int ntasi_agx_async_fence_is_signaled(
    const struct ntasi_agx_async_fence_store *store, uint64_t token,
    bool *out_signaled);

/* Snapshot the exact currently-bound fence and retain it for the caller.
 * Later replacement of key cannot change this captured fence. */
int ntasi_agx_async_output_snapshot(
    struct ntasi_agx_async_fence_store *store, uint64_t key,
    uint64_t *out_fence_token);
int ntasi_agx_async_output_query(
    const struct ntasi_agx_async_fence_store *store, uint64_t key,
    uint64_t *out_fence_token, bool *out_signaled);
/* Bind an adapter-imported payload token. The binding retains token and
 * atomically replaces/releases the previous payload for key. */
int ntasi_agx_async_output_bind(
    struct ntasi_agx_async_fence_store *store, uint64_t key,
    uint64_t fence_token);
/* Drop a sync object's binding reference. Captured tokens and submissions keep
 * their own references, so unbinding cannot invalidate persistent work. */
int ntasi_agx_async_output_unbind(
    struct ntasi_agx_async_fence_store *store, uint64_t key);

void ntasi_agx_async_scheduler_init(
    struct ntasi_agx_async_scheduler *scheduler);
int ntasi_agx_async_queue_open(
    struct ntasi_agx_async_scheduler *scheduler, uint32_t queue_id,
    uint32_t *out_generation);
int ntasi_agx_async_queue_close(
    struct ntasi_agx_async_scheduler *scheduler, uint32_t queue_id,
    uint32_t generation);

/*
 * Successful acceptance is the userspace SUBMIT-success boundary:
 * - dependency tokens have been retained,
 * - every output key visibly names completion_fence_token,
 * - the copied record owns context_cookie until a terminal API returns it.
 * A failed call is mutation-free.
 */
int ntasi_agx_async_accept(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences,
    const struct ntasi_agx_async_submit *submit,
    uint64_t *out_submission_token, uint64_t *out_completion_fence_token,
    bool *out_enqueue_passive_worker);

/* Sticky signal plus dependency propagation. The returned boolean tells the
 * adapter to enqueue a PASSIVE drain worker; duplicate signals are coalesced.
 * One drain worker may call worker_take_next() until no queue is pending. */
int ntasi_agx_async_signal(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences, uint64_t fence_token,
    bool *out_enqueue_passive_worker);

/* PASSIVE-only adapter seam. Exactly one ready FIFO head becomes worker-owned.
 * worker_publish marks the irreversible hardware boundary; worker_defer puts
 * a pre-publication context back at the head without losing it. */
int ntasi_agx_async_worker_take(
    struct ntasi_agx_async_scheduler *scheduler, uint32_t queue_id,
    uint32_t generation, struct ntasi_agx_async_ready *out_ready);
int ntasi_agx_async_worker_take_next(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_ready *out_ready);
int ntasi_agx_async_worker_publish(
    struct ntasi_agx_async_scheduler *scheduler, uint64_t submission_token);
int ntasi_agx_async_worker_defer(
    struct ntasi_agx_async_scheduler *scheduler, uint64_t submission_token,
    bool *out_enqueue_passive_worker);

/* Terminal completion/failure signals the immutable completion fence, releases
 * dependency ownership, removes the FIFO head, and returns context ownership.
 * A WAITING/READY record may instead be canceled before worker ownership. */
int ntasi_agx_async_finish(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences, uint64_t submission_token,
    struct ntasi_agx_async_terminal *out_terminal);
int ntasi_agx_async_cancel(
    struct ntasi_agx_async_scheduler *scheduler,
    struct ntasi_agx_async_fence_store *fences, uint64_t submission_token,
    struct ntasi_agx_async_terminal *out_terminal);

#endif /* NTASI_AGX_ASYNC_SYNC_H */
