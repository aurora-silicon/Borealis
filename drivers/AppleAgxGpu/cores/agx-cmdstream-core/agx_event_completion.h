/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_EVENT_COMPLETION_H
#define NTASI_AGX_EVENT_COMPLETION_H

/*
 * Host-only Event-channel completion intake coordinator.
 *
 * Linux Asahi 030248d channel.rs polls a Flag bitmap in ascending slot order,
 * EventManager::signal resolves each slot to its WorkQueue owner, and
 * WorkQueue::signal samples the monotonically increasing event stamp.  This
 * coordinator binds that source-pinned ordering and terminal-event ownership
 * to the portable queue and completion-owner ledgers. Fault terminates every
 * hardware-live queue, Timeout terminates every hardware-live queue while
 * distinguishing its culprit slot, and ChannelError marks only the exact work
 * range through its slot/value so the owning queue remains reusable after
 * RecoverChannel. It performs no ring consumption, MMIO, RTKit, fence
 * signaling, or firmware recovery. The caller must hold the lock that
 * serializes both ledgers.
 */

#include "agx_event_drain.h"
#include "agx_submission_owner.h"

#include <stdint.h>

#define NTASI_AGX_EVENT_COMPLETION_MAX_ACTIONS \
    NTASI_AGX_QUEUE_MAX_SUBMISSIONS

enum ntasi_agx_event_completion_status {
    NTASI_AGX_EVENT_COMPLETION_OK = 0,
    NTASI_AGX_EVENT_COMPLETION_ERR_ARGUMENT = -1,
    NTASI_AGX_EVENT_COMPLETION_ERR_STATE = -2,
    NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER = -3,
    NTASI_AGX_EVENT_COMPLETION_ERR_LEDGER = -4,
    NTASI_AGX_EVENT_COMPLETION_ERR_OWNER = -5,
    NTASI_AGX_EVENT_COMPLETION_ERR_UNSUPPORTED = -6,
    NTASI_AGX_EVENT_COMPLETION_ERR_POISONED = -7,
};

enum ntasi_agx_event_completion_action_kind {
    NTASI_AGX_EVENT_COMPLETION_ACTION_NONE = 0,
    NTASI_AGX_EVENT_COMPLETION_ACTION_ABORT = 1,
    NTASI_AGX_EVENT_COMPLETION_ACTION_SUCCESS = 2,
    NTASI_AGX_EVENT_COMPLETION_ACTION_FAILURE = 3,
};

enum ntasi_agx_event_completion_slot_class {
    NTASI_AGX_EVENT_COMPLETION_SLOT_NONE = 0,
    NTASI_AGX_EVENT_COMPLETION_SLOT_STALE = 1,
    NTASI_AGX_EVENT_COMPLETION_SLOT_DUPLICATE = 2,
    NTASI_AGX_EVENT_COMPLETION_SLOT_PROGRESS = 3,
    NTASI_AGX_EVENT_COMPLETION_SLOT_INVALID = 4,
};

struct ntasi_agx_event_completion_action {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint32_t owner_slot;
    enum ntasi_agx_event_completion_action_kind kind;
    enum ntasi_agx_queue_fault fault;
};

struct ntasi_agx_event_completion_transaction {
    enum ntasi_agx_event_kind event_kind;
    uint32_t fired_count;
    uint32_t stale_count;
    uint32_t duplicate_count;
    uint32_t progress_count;
    uint32_t invalid_count;
    uint32_t action_count;
    uint8_t fired_slot[NTASI_AGX_EVENT_DRAIN_MAX_FIRED];
    uint8_t slot_class[NTASI_AGX_EVENT_DRAIN_MAX_FIRED];
    uint32_t observed_stamp[NTASI_AGX_EVENT_DRAIN_MAX_FIRED];
    uint32_t slot_queue_id[NTASI_AGX_EVENT_DRAIN_MAX_FIRED];
    /* Zero or the exact ntasi_agx_queue_fault for this logical queue. */
    uint8_t fault_queue[NTASI_AGX_QUEUE_MAX_LOGICAL];
    uint32_t channel_queue_id;
    uint32_t channel_queue_generation;
    uint32_t channel_event_slot;
    uint32_t channel_pipe_type;
    uint32_t channel_event_value;
    uint32_t channel_observed_stamp;
    struct ntasi_agx_event_completion_action
        actions[NTASI_AGX_EVENT_COMPLETION_MAX_ACTIONS];
    uint64_t ledger_digest;
    uint64_t plan_digest;
    uint8_t state;
    uint8_t reserved[7];
};

/* Accepts source-complete Flag/Fault/Timeout/ChannelError messages. GrowTVB
 * is a buffer-management request, never completion, and remains UNSUPPORTED. */
int ntasi_agx_event_completion_prepare(
    const struct ntasi_agx_event_drain_transaction *event,
    const struct ntasi_agx_queue_store *queues,
    const struct ntasi_agx_submission_owner_store *owners,
    struct ntasi_agx_event_completion_transaction *transaction);

/* Applies the prepared plan once. Any unexpected cross-ledger failure after
 * mutation poisons the transaction; there is deliberately no rollback after
 * firmware completion has been observed. */
int ntasi_agx_event_completion_apply(
    const struct ntasi_agx_event_drain_transaction *event,
    struct ntasi_agx_queue_store *queues,
    struct ntasi_agx_submission_owner_store *owners,
    struct ntasi_agx_event_completion_transaction *transaction);

int ntasi_agx_event_completion_abort(
    struct ntasi_agx_event_completion_transaction *transaction);

#endif /* NTASI_AGX_EVENT_COMPLETION_H */
