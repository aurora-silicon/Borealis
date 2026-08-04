/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_EVENT_DRAIN_H
#define NTASI_AGX_EVENT_DRAIN_H

/*
 * Portable, reversible model of one G14X/V13.5 firmware Event-channel RX
 * entry.  Geometry and message layouts are sourced from Linux Asahi
 * `drivers/gpu/drm/asahi/{channel.rs,fw/channels.rs}` and m1n1
 * `proxyclient/m1n1/fw/agx/channels.py` through agx_cmdstream.
 *
 * prepare snapshots the entry at rptr without interpreting or consuming it;
 * interpret decodes the immutable snapshot and samples fired event stamps;
 * advance publishes only the next rptr.  A platform adapter must provide the
 * acquire/release barriers around firmware-shared memory.  No MMIO, cache
 * maintenance, interrupt acknowledgement, queue mutation, or fence signaling
 * occurs here.
 */

#include "agx_cmdstream.h"
#include "agx_event_backing.h"
#include "agx_queue.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_EVENT_DRAIN_RING_COUNT 0x100u
#define NTASI_AGX_EVENT_DRAIN_MAX_FIRED NTASI_AGX_EVENT_SLOT_COUNT

enum ntasi_agx_event_drain_status {
    NTASI_AGX_EVENT_DRAIN_OK = 0,
    NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT = -1,
    NTASI_AGX_EVENT_DRAIN_ERR_VERSION = -2,
    NTASI_AGX_EVENT_DRAIN_ERR_GEOMETRY = -3,
    NTASI_AGX_EVENT_DRAIN_ERR_EMPTY = -4,
    NTASI_AGX_EVENT_DRAIN_ERR_STALE = -5,
    NTASI_AGX_EVENT_DRAIN_ERR_TAMPER = -6,
    NTASI_AGX_EVENT_DRAIN_ERR_STATE = -7,
    NTASI_AGX_EVENT_DRAIN_ERR_DECODE = -8,
};

struct ntasi_agx_event_drain_buffer {
    uint8_t *data;
    size_t size;
    uint64_t dva;
};

struct ntasi_agx_event_channel_live {
    struct ntasi_agx_event_drain_buffer ring;
    struct ntasi_agx_event_drain_buffer state;
    struct ntasi_agx_event_drain_buffer firmware_stamps;
    unsigned int channel;
};

struct ntasi_agx_event_drain_result {
    enum ntasi_agx_event_kind kind;
    uint32_t fired_count;
    uint8_t fired_slot[NTASI_AGX_EVENT_DRAIN_MAX_FIRED];
    uint32_t observed_stamp[NTASI_AGX_EVENT_DRAIN_MAX_FIRED];
    uint32_t timeout_counter;
    uint32_t timeout_unk;
    int32_t timeout_slot;
    uint32_t grow_vm_id;
    uint32_t grow_buffer_id;
    uint32_t grow_counter;
    uint32_t channel_error_type;
    uint32_t channel_pipe_type;
    uint32_t channel_event_slot;
    uint32_t channel_event_value;
    uint32_t channel_observed_stamp;
};

struct ntasi_agx_event_drain_transaction {
    struct ntasi_agx_ver version;
    uintptr_t ring_cpu;
    uintptr_t state_cpu;
    uintptr_t firmware_stamps_cpu;
    uint64_t ring_dva;
    uint64_t state_dva;
    uint64_t firmware_stamps_dva;
    size_t ring_size;
    size_t state_size;
    size_t firmware_stamps_size;
    uint64_t entry_offset;
    uint32_t ring_count;
    uint32_t message_size;
    uint32_t before_rptr;
    uint32_t before_wptr;
    uint32_t after_rptr;
    uint32_t pending_count;
    uint32_t published_wptr;
    unsigned int channel;
    uint8_t ring_was_full;
    uint8_t state;
    uint8_t reserved[2];
    uint8_t message[NTASI_AGX_EVENT_MSG_SIZE];
    struct ntasi_agx_event_drain_result result;
};

/* Logical ownership is not present on the Event-channel wire.  This separate
 * matcher therefore carries the queue ledger identity that a future Windows
 * adapter must validate under SubmissionLock before calling queue completion. */
struct ntasi_agx_event_completion_expectation {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint32_t target_stamp;
    uint8_t event_slot;
    uint8_t reserved[3];
};

struct ntasi_agx_event_completion_match {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint32_t target_stamp;
    uint32_t observed_stamp;
    uint8_t event_slot;
    uint8_t fired;
    uint8_t reached;
    uint8_t reserved;
};

int ntasi_agx_event_drain_prepare(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    struct ntasi_agx_event_drain_transaction *transaction);
int ntasi_agx_event_drain_interpret(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    struct ntasi_agx_event_drain_transaction *transaction);
int ntasi_agx_event_drain_advance(
    const struct ntasi_agx_ver *version,
    struct ntasi_agx_event_channel_live *live,
    struct ntasi_agx_event_drain_transaction *transaction);
int ntasi_agx_event_drain_rollback(
    const struct ntasi_agx_ver *version,
    struct ntasi_agx_event_channel_live *live,
    struct ntasi_agx_event_drain_transaction *transaction);
int ntasi_agx_event_drain_commit(
    struct ntasi_agx_event_drain_transaction *transaction);
int ntasi_agx_event_drain_abort(
    struct ntasi_agx_event_drain_transaction *transaction);
int ntasi_agx_event_drain_match_completion(
    const struct ntasi_agx_event_drain_transaction *transaction,
    const struct ntasi_agx_event_completion_expectation *expectation,
    struct ntasi_agx_event_completion_match *match);

#endif /* NTASI_AGX_EVENT_DRAIN_H */
