/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_BARRIER_ELISION_H
#define AGXW_BARRIER_ELISION_H

/*
 * WDDM-only explicit-barrier elision policy.
 *
 * A barrier is synchronization, not an optimization hint.  The caller may
 * remove only an index-zero dependency on an earlier submission, and only
 * while holding the lock which freezes both ledgers represented here.  The
 * paired Event samples must have been taken after device-to-CPU cache
 * synchronization of the firmware-private backing.
 */

#include <stdbool.h>
#include <stdint.h>

#include "agx_cmdstream.h"
#include "agx_queue.h"
#include "agx_submit_plan.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_barrier_elision_reason {
    AGXW_BARRIER_ELISION_REASON_NONE = 0,
    AGXW_BARRIER_ELISION_REASON_NOT_EXPLICIT = 1,
    AGXW_BARRIER_ELISION_REASON_NOT_PRIOR_SUBMISSION = 2,
    AGXW_BARRIER_ELISION_REASON_BACKING_NOT_INVALIDATED = 3,
    AGXW_BARRIER_ELISION_REASON_SOURCE_IDENTITY = 4,
    AGXW_BARRIER_ELISION_REASON_STAMPS_NOT_REACHED = 5,
    AGXW_BARRIER_ELISION_REASON_SOURCE_NOT_RETIRED = 6,
    AGXW_BARRIER_ELISION_REASON_SCHEDULER_NOT_TERMINAL = 7,
    AGXW_BARRIER_ELISION_REASON_PLAN_COUNT = 8,
    AGXW_BARRIER_ELISION_REASON_ELIDED = 9,
};

struct agxw_barrier_source_snapshot {
    bool backing_invalidated;
    uint8_t source_pipe;
    uint8_t source_slot;
    uint8_t reserved[2];
    uint32_t source_queue_id;
    uint32_t source_queue_generation;
    uint32_t source_target_stamp;
    uint32_t driver_stamp;
    uint32_t firmware_stamp;
    uint64_t source_terminal_token;
    uint32_t source_scheduler_fence_id;
};

/* Durable success receipt published by the WDDM completion dispatcher only
 * after dxgkrnl accepted its notification and the live queue/owner ledgers
 * committed their terminal release. */
struct agxw_barrier_terminal_receipt {
    uint64_t token;
    uint32_t scheduler_fence_id;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint32_t target_stamp;
    uint8_t pipe;
    bool valid;
    uint8_t reserved[2];
};

bool agxw_barrier_terminal_receipt_publish(
    struct agxw_barrier_terminal_receipt *receipt,
    uint64_t token,
    uint32_t scheduler_fence_id,
    uint32_t queue_id,
    uint32_t queue_generation,
    uint32_t target_stamp,
    uint32_t pipe,
    bool scheduler_notified,
    bool ledger_committed,
    bool succeeded,
    bool faulted);
void agxw_barrier_terminal_receipt_clear(
    struct agxw_barrier_terminal_receipt *receipt);

/* Returns true only when it removed the selected barrier and adjusted the
 * destination ring reservation count.  Every failed proof preserves the plan
 * byte-for-byte and reports the first failed condition through out_reason. */
bool agxw_barrier_elision_apply(
    struct ntasi_agx_submit_plan *plan,
    uint32_t command_index,
    uint32_t barrier_kind,
    const struct agxw_barrier_source_snapshot *snapshot,
    const struct ntasi_agx_queue_store *queues,
    const struct agxw_barrier_terminal_receipt *receipt,
    enum agxw_barrier_elision_reason *out_reason);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_BARRIER_ELISION_H */
