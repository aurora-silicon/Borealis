/* SPDX-License-Identifier: MIT */
#ifndef AGXW_SCHEDULER_NOTIFICATION_H
#define AGXW_SCHEDULER_NOTIFICATION_H

/*
 * Allocation-free scheduler-terminal encoding shared by the WDDM platform
 * layer and its host tests.  Paging terminals are CPU-completed VidMm work,
 * not firmware outcomes: they survive an adapter-reset fence-epoch discard.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AGXW_SCHEDULER_NOTIFICATION_VALID  (UINT64_C(1) << 63)
#define AGXW_SCHEDULER_NOTIFICATION_PAGING (UINT64_C(1) << 33)
#define AGXW_SCHEDULER_NOTIFICATION_FAULT  (UINT64_C(1) << 32)

static inline uint64_t agxw_scheduler_notification_pack(
    uint32_t fence_id, bool fault, bool paging)
{
    return AGXW_SCHEDULER_NOTIFICATION_VALID |
           (paging ? AGXW_SCHEDULER_NOTIFICATION_PAGING : UINT64_C(0)) |
           (fault ? AGXW_SCHEDULER_NOTIFICATION_FAULT : UINT64_C(0)) |
           (uint64_t)fence_id;
}

static inline bool agxw_scheduler_notification_is_paging(uint64_t packed)
{
    return (packed & (AGXW_SCHEDULER_NOTIFICATION_VALID |
                      AGXW_SCHEDULER_NOTIFICATION_PAGING)) ==
           (AGXW_SCHEDULER_NOTIFICATION_VALID |
            AGXW_SCHEDULER_NOTIFICATION_PAGING);
}

/* Compact the logical ring in place, retaining only paging terminals and
 * preserving their FIFO order.  Starting the write cursor at head makes the
 * transformation safe even when the occupied interval wraps: write never
 * advances beyond the current read position in logical ring order. */
static inline bool agxw_scheduler_notification_retain_paging(
    uint64_t *entries, uint32_t capacity, uint32_t head, uint32_t count,
    uint32_t *retained_head, uint32_t *retained_tail,
    uint32_t *retained_count)
{
    uint32_t read_index;
    uint32_t write_index;
    uint32_t retained;
    uint32_t offset;

    if (entries == NULL || capacity == 0u || head >= capacity ||
        count > capacity || retained_head == NULL || retained_tail == NULL ||
        retained_count == NULL)
        return false;

    read_index = head;
    write_index = head;
    retained = 0u;
    for (offset = 0u; offset < count; offset++) {
        uint64_t packed = entries[read_index];

        read_index = (read_index + 1u) % capacity;
        if (!agxw_scheduler_notification_is_paging(packed))
            continue;
        entries[write_index] = packed;
        write_index = (write_index + 1u) % capacity;
        retained++;
    }
    read_index = write_index;
    for (offset = retained; offset < count; offset++) {
        entries[read_index] = UINT64_C(0);
        read_index = (read_index + 1u) % capacity;
    }

    *retained_head = retained != 0u ? head : 0u;
    *retained_tail = retained != 0u ? write_index : 0u;
    *retained_count = retained;
    return true;
}

/*
 * Complete a drain-to-idle scheduler boundary without handing the preempt
 * FIFO to a timer.  The platform publish callback drains every preempt that
 * is ready at this boundary and returns before the one scheduler-DPC request
 * is issued.  A non-idle completion still requests its ordinary DPC but must
 * not inspect the preempt FIFO.
 *
 * The callbacks make the ordering executable in host tests while keeping the
 * coordinator allocation-free.  `publish_ready` reports both whether work is
 * still pending and how many PREEMPTED notifications it published.  A FALSE
 * DPC result means the platform coalesced or deferred the request; the request
 * itself was nevertheless made exactly once.
 */
typedef bool (*agxw_preempt_tail_publish_ready_fn)(
    void *context, uint32_t *published_count);
typedef bool (*agxw_preempt_tail_request_dpc_fn)(void *context);

struct agxw_preempt_tail_result {
    uint32_t published_count;
    bool publish_attempted;
    bool pending_after_publish;
    bool dpc_request_result;
};

static inline bool agxw_preempt_tail_dispatch(
    bool became_idle, void *context,
    agxw_preempt_tail_publish_ready_fn publish_ready,
    agxw_preempt_tail_request_dpc_fn request_dpc,
    struct agxw_preempt_tail_result *result)
{
    struct agxw_preempt_tail_result next = {0};

    if (request_dpc == NULL || result == NULL ||
        (became_idle && publish_ready == NULL))
        return false;

    if (became_idle) {
        next.publish_attempted = true;
        next.pending_after_publish =
            publish_ready(context, &next.published_count);
    }
    next.dpc_request_result = request_dpc(context);
    *result = next;
    return true;
}

typedef void (*agxw_scheduler_worker_service_fn)(void *context);

struct agxw_scheduler_worker_result {
    uint32_t legacy_published_count;
    uint32_t preempt_published_count;
    bool legacy_pending;
    bool preempt_pending;
    bool dpc_request_attempted;
    bool dpc_request_result;
};

/* The PASSIVE scheduler worker owns the only legal fallback delivery context.
 * Drain CPU-completed legacy terminals first because their FIFO is part of
 * the preempt-ready predicate, service hardware/fence progress, then publish
 * ready preempts.  All synthetic notifications share one DPC request. */
static inline bool agxw_scheduler_worker_dispatch(
    void *context,
    agxw_preempt_tail_publish_ready_fn drain_legacy,
    agxw_scheduler_worker_service_fn service,
    agxw_preempt_tail_publish_ready_fn drain_preempt,
    agxw_preempt_tail_request_dpc_fn request_dpc,
    struct agxw_scheduler_worker_result *result)
{
    struct agxw_scheduler_worker_result next = {0};

    if (drain_legacy == NULL || service == NULL ||
        drain_preempt == NULL || request_dpc == NULL || result == NULL)
        return false;

    next.legacy_pending =
        drain_legacy(context, &next.legacy_published_count);
    service(context);
    next.preempt_pending =
        drain_preempt(context, &next.preempt_published_count);
    if (next.legacy_published_count != 0u ||
        next.preempt_published_count != 0u) {
        next.dpc_request_attempted = true;
        next.dpc_request_result = request_dpc(context);
    }
    *result = next;
    return true;
}

struct agxw_scheduler_timer_plan {
    bool retry_residual_dpc;
    bool queue_passive_worker;
};

/* A residual DPC generation and pending synthetic terminals are independent
 * work.  Retrying the former must not consume the timer firing that hands the
 * latter to PASSIVE_LEVEL. */
static inline struct agxw_scheduler_timer_plan agxw_scheduler_timer_plan(
    bool residual_generation, bool started, bool display_started,
    bool stopping, bool retained_stop)
{
    struct agxw_scheduler_timer_plan plan;

    plan.retry_residual_dpc =
        residual_generation && ((!retained_stop && started) ||
                                display_started);
    plan.queue_passive_worker = !stopping && !retained_stop && started;
    return plan;
}

#endif /* AGXW_SCHEDULER_NOTIFICATION_H */
