/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_SUBMIT_H
#define AGXW_SUBMIT_H

/* WDDM-private ABI validation followed by the proven Asahi submit planner. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "agx_queue.h"
#include "agx_submission_bindings.h"
#include "agx_submission_materialize.h"
#include "agx_submission_ring.h"
#include "agx_submit_plan.h"
#include "agxw_contract.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_submit_status {
    AGXW_SUBMIT_OK = 0,
    AGXW_SUBMIT_ERR_ARGUMENT = -1,
    AGXW_SUBMIT_ERR_PRIVATE = -2,
    AGXW_SUBMIT_ERR_SYNC = -3,
    AGXW_SUBMIT_ERR_PLAN = -4
};

enum agxw_submit_fence_status {
    AGXW_SUBMIT_FENCE_READY = 0,
    AGXW_SUBMIT_FENCE_PENDING = 1,
    AGXW_SUBMIT_FENCE_ERR_ARGUMENT = -1,
    AGXW_SUBMIT_FENCE_ERR_PRIVATE = -2,
    AGXW_SUBMIT_FENCE_ERR_READ = -3
};

typedef int (*agxw_submit_fence_read_fn)(
    void *context, uint64_t gpu_va, uint64_t *value);

struct agxw_submit_preflight {
    struct ntasi_agx_submit_plan plan;
};

/* Reversible part of a WDDM submission.  This object is deliberately
 * pool-sized: materialized command arrays and the shadow ring must never be
 * placed on a kernel stack.  It owns a queue reservation from PREPARED until
 * abort or publication, but owns none of the allocation bindings passed to
 * prepare(). */
enum agxw_submit_transaction_state {
    AGXW_SUBMIT_TRANSACTION_EMPTY = 0,
    AGXW_SUBMIT_TRANSACTION_RESERVED = 1,
    AGXW_SUBMIT_TRANSACTION_PREPARED = 2,
    AGXW_SUBMIT_TRANSACTION_ARMED = 3,
    AGXW_SUBMIT_TRANSACTION_PUBLISHED = 4
};

enum agxw_submit_transaction_status {
    AGXW_SUBMIT_TRANSACTION_OK = 0,
    AGXW_SUBMIT_TRANSACTION_ERR_ARGUMENT = -1,
    AGXW_SUBMIT_TRANSACTION_ERR_STATE = -2,
    AGXW_SUBMIT_TRANSACTION_ERR_QUEUE = -3,
    AGXW_SUBMIT_TRANSACTION_ERR_MATERIALIZE = -4,
    AGXW_SUBMIT_TRANSACTION_ERR_RING = -5,
    AGXW_SUBMIT_TRANSACTION_ERR_DURABILITY = -6
};

struct agxw_submit_transaction {
    enum agxw_submit_transaction_state state;
    uint32_t reserved;
    uint64_t submission_fence_id;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_submission_materialized materialized;
    struct ntasi_agx_submission_shadow_ring shadow;
    struct ntasi_agx_submission_materialize_diag materialize_diag;
};

/* `out` is zeroed on every failure. The caller allocates it outside the
 * kernel stack; the fixed 64-command plan is deliberately substantial. */
int agxw_submit_preflight_build(
    const uint8_t *cmdbuf,
    size_t cmdbuf_size,
    const struct agxw_submit_private *private_data,
    uint32_t private_size,
    bool prior_render_event,
    bool prior_compute_event,
    struct agxw_submit_preflight *out);

/* Check only the canonical wait prefix of a validated version-4 packet.
 * READY also covers older packet versions and a version-4 packet with no
 * waits.  The platform callback reads one aligned current-value GPU VA from
 * the submitting process address space while its page tables are stable. */
int agxw_submit_fence_waits_ready(
    const struct agxw_submit_private *private_data,
    uint32_t private_size,
    agxw_submit_fence_read_fn read,
    void *read_context);

/* Reserve, materialize, and compose into non-live backing.  Queue mutation is
 * limited to a PREPARED reservation.  Any failure after reserve aborts that
 * reservation before returning and resets transaction to EMPTY. A
 * materializer failure retains only materialize_diag for telemetry. */
int agxw_submit_transaction_prepare(
    struct ntasi_agx_queue_store *queues,
    uint32_t queue_id,
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps
        timestamps[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    struct agxw_submit_transaction *transaction);

/* Render preparation must reserve its optional InitBuffer entry before it
 * takes a queue-persistent Scene/TPC reference. Split reserve/materialize
 * preserves that ordering while the combined helper above remains available
 * for compute-only callers. */
int agxw_submit_transaction_reserve(
    struct ntasi_agx_queue_store *queues,
    uint32_t queue_id,
    const uint32_t command_count[NTASI_AGX_QUEUE_PIPE_COUNT],
    const uint32_t event_count[NTASI_AGX_QUEUE_PIPE_COUNT],
    struct agxw_submit_transaction *transaction);
int agxw_submit_transaction_materialize(
    struct ntasi_agx_queue_store *queues,
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps
        timestamps[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    struct agxw_submit_transaction *transaction);

/* Arm only after the caller has made every UAT/allocation binding durable and
 * installed an owner for SubmissionFenceId.  Neither flag implies live-ring
 * or ASC transport visibility; those must remain false until publication. */
int agxw_submit_transaction_arm(
    struct ntasi_agx_queue_store *queues,
    struct agxw_submit_transaction *transaction,
    uint64_t submission_fence_id,
    bool backing_durable,
    bool scheduler_fence_owned);

/* Roll back PREPARED or locally ARMED work only while no live firmware pointer
 * or transport write exists.  ARMED is first returned to PREPARED using the
 * retained-owner primitive, then aborted. */
int agxw_submit_transaction_abort(
    struct ntasi_agx_queue_store *queues,
    struct agxw_submit_transaction *transaction,
    bool live_visibility);

/* This is the irrevocable ledger boundary.  It is intentionally gated on all
 * three platform facts which WDDM must establish before queue_publish(): the
 * shadow ring is live, transport accepted the run request, and a completion
 * route can translate the event into DXGK_INTERRUPT_DMA_COMPLETED. */
int agxw_submit_transaction_publish(
    struct ntasi_agx_queue_store *queues,
    struct agxw_submit_transaction *transaction,
    bool live_ring_visible,
    bool transport_accepted,
    bool completion_route_ready);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_SUBMIT_H */
