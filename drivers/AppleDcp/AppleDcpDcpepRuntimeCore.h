/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_DCPEP_RUNTIME_CORE_H
#define ASI_APPLE_DCP_DCPEP_RUNTIME_CORE_H

#include "AppleDcpDcpepCore.h"
#include "../AppleRtkit/AppleRtkitRuntimeCore.h"

/*
 * ============================================================================
 * GOVERNING RULE FOR EVERY INBOUND MESSAGE ON THIS PATH
 *
 *   Dispatch by endpoint and type.
 *   Unrecognised is ignorable-and-logged.
 *   Fatal is reserved for recognised-and-impossible.
 * ============================================================================
 *
 * This is written down because violating it produced a could-never-have-worked
 * bug here, and the same shape was then found in the render driver's own
 * completion path. The failure mode is always the same: a drain loop decides
 * what it will accept by ALLOWLIST -- "anything that is not exactly the thing
 * I am waiting for is a protocol error" -- and then something perfectly legal
 * that the author did not think about arrives and poisons the whole path.
 *
 * The two instances found here:
 *
 *   1. A DCP-initiated callback arriving while an AP call was outstanding was
 *      treated as ERR_PROTOCOL. But DCP interleaves its callbacks with the
 *      AP's calls by design (Asahi dispatches both from one RTKit thread,
 *      drivers/gpu/drm/apple/iomfb.c:330-344), so any A407/A408 that provoked
 *      one would have failed -- including every swap that would have produced
 *      the D589 completion this driver exists to observe.
 *
 *   2. An RTKit application message from an endpoint this runtime does not
 *      model was treated as ERR_PROTOCOL. Another endpoint speaking is not
 *      this endpoint's error. Dropping it can only stall that endpoint;
 *      failing our call because it spoke is strictly worse, and it makes
 *      correctness depend on which coprocessor services happen to be chatty.
 *
 * Applying the rule concretely:
 *
 *   - Wrong endpoint            -> ignore, count. Not ours to interpret.
 *   - Unmodelled callback tag   -> answer with zeros, ACK, count. DCP is
 *                                  waiting on us; leaving it waiting is worse
 *                                  than a conservative answer.
 *   - Malformed dcpep framing   -> FATAL. This IS recognised-and-impossible:
 *                                  a length that overruns its own channel is
 *                                  not a message we failed to model, it is a
 *                                  message that cannot be true, and reading
 *                                  further would mean trusting shared memory
 *                                  a peer has already contradicted.
 *   - Transport failure         -> FATAL. Nothing can proceed.
 *
 * Every ignorable case is counted, and the first of each is identified, so
 * "we ignored something" is always visible in the telemetry snapshot rather
 * than silent.
 */

enum asi_dcp_dcpep_runtime_status {
    ASI_DCP_DCPEP_RUNTIME_OK = 0,
    ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE = 1,
    ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE = 2,
    ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT = -180,
    ASI_DCP_DCPEP_RUNTIME_ERR_STATE = -181,
    ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT = -182,
    ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT = -183,
    ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL = -184,
    ASI_DCP_DCPEP_RUNTIME_ERR_RANGE = -185,
    ASI_DCP_DCPEP_RUNTIME_ERR_FIRMWARE = -186,
};

/* Endpoint 0x37 start is asynchronous.  The old initialization wait inherited
 * RTKit's generic 4096-poll budget and the Windows pump stalled for one
 * microsecond, so a healthy endpoint that needed more than roughly 4 ms to
 * publish InitComplete was silently demoted to the iBoot-only path.  Use a
 * real elapsed-time contract instead.  The platform wait hook sleeps for this
 * interval; the monotonic clock, not the number of polls, is authoritative. */
#define ASI_DCP_DCPEP_INIT_TIMEOUT_US UINT64_C(500000)
#define ASI_DCP_DCPEP_WAIT_INTERVAL_US 100u

struct asi_dcp_dcpep_runtime_ops {
    /* Called after an empty mailbox poll.  It must return within a bounded
     * interval; PASSIVE platform implementations should yield rather than
     * busy-spin. */
    int (*pump)(void *opaque);
    /* Optional handler for another RTKit application endpoint consumed while
     * a dcpep call is waiting. */
    int (*other_application)(void *opaque,
                             const struct ntasi_asc_message *message);
    /*
     * Optional handler for a DCP-initiated dcpep callback observed while this
     * runtime is waiting (for InitComplete or for a call's ACK).
     *
     * `input` points at `input_len` bytes inside the shared region and is
     * only valid for the duration of the call. `output` is the callee's
     * reply region, already zero-filled (Asahi
     * drivers/gpu/drm/apple/iomfb.c:281-283 does the same), or NULL when
     * `output_len` is zero. Write the reply in place.
     *
     * Return 0 if the callback was recognised and answered; non-zero to
     * decline it. Either way the runtime acknowledges the callback -- see
     * the acknowledgement note on asi_dcp_dcpep_runtime_call.
     */
    int (*callback)(void *opaque, const char tag[4], const uint8_t *input,
                    uint32_t input_len, uint8_t *output, uint32_t output_len);
    /* Monotonic microsecond clock used to enforce the InitComplete deadline.
     * It is required because a poll count is not a time bound. */
    uint64_t (*now_us)(void *opaque);
};

struct asi_dcp_dcpep_runtime {
    struct ntasi_rtkit_runtime *rtkit;
    struct asi_dcp_dcpep_runtime_ops ops;
    void *opaque;
    uint8_t *shmem;
    uint64_t shmem_dva;
    size_t shmem_size;
    uint32_t command_offset;
    uint8_t initialized;
    uint8_t call_pending;
    /* Diagnostics. `callbacks_declined` counting up while `callbacks_seen`
     * grows is the signature of a firmware revision whose callback set this
     * driver does not model; `last_declined_tag` names the first one. */
    uint32_t callbacks_seen;
    uint32_t callbacks_declined;
    char last_declined_tag[4];
    /* Application messages from an endpoint this runtime does not model, and
     * the first such endpoint. Non-zero is not an error; it is the record
     * that the governing rule above was exercised. */
    uint32_t foreign_messages;
    uint8_t first_foreign_endpoint;
    uint32_t unrecognised_messages;
    uint64_t first_unrecognised_payload;
    /* InitComplete handshake observability.  These remain available after a
     * failed initialize so the caller can distinguish a quick protocol error
     * from a healthy but late endpoint. */
    uint32_t init_poll_count;
    uint64_t init_elapsed_us;
    /* Exact SetShmem handshake transcript.  These fields deliberately
     * survive asi_dcp_dcpep_runtime_stop() so a failed optional bring-up can
     * be copied into durable start telemetry after the runtime has released
     * its shared-memory ownership.  first/last are endpoint-0x37 payloads,
     * not shared-memory contents. */
    int32_t init_core_status;
    uint32_t init_message_count;
    uint32_t init_ignored_messages;
    uint64_t init_shmem_dva;
    uint64_t init_set_shmem_payload;
    uint64_t init_first_payload;
    uint64_t init_last_payload;
};

/* Builds a command input directly in the runtime's serialized command
 * channel.  Large fixed-layout methods such as V13.5 A408 are 0x1884 bytes;
 * constructing them here avoids both an oversized kernel stack frame and a
 * second copy.  The runtime zeroes the complete input/output region before
 * invoking the builder.  Return zero from the builder on success. */
typedef int (*asi_dcp_dcpep_runtime_input_builder)(
    void *opaque, uint8_t *input, uint32_t input_len);

/* The caller owns the 1 MiB DART-mapped allocation.  This layer only writes
 * the dcpep shared memory and sends endpoint 0x37 RTKit messages. */
int asi_dcp_dcpep_runtime_init(
    struct asi_dcp_dcpep_runtime *runtime,
    struct ntasi_rtkit_runtime *rtkit, uint8_t *shmem, size_t shmem_size,
    uint64_t shmem_dva,
    const struct asi_dcp_dcpep_runtime_ops *ops, void *opaque);

/* Send SetShmem and wait for InitComplete. */
int asi_dcp_dcpep_runtime_initialize(
    struct asi_dcp_dcpep_runtime *runtime);

/*
 * Synchronous command-channel call.  The response is copied from the shared
 * channel only after the DCP ACK has arrived.
 *
 * DCP-initiated callbacks are serviced inline while waiting, because DCP
 * interleaves them with the AP's own calls -- Asahi dispatches them from the
 * same RTKit thread that is carrying an outstanding call
 * (drivers/gpu/drm/apple/iomfb.c:330-344), and a runtime that treated one as
 * a protocol error could not complete A407/A408 at all.
 *
 * DELIBERATE DEVIATION FROM ASAHI: an unrecognised callback is still
 * acknowledged here, with its reply region left zeroed. Asahi warns and
 * returns without acknowledging (iomfb.c:271-274), which is survivable for a
 * driver whose caller is asynchronous; for a bounded synchronous caller it
 * would guarantee a timeout instead. Answering with zeros is the
 * conservative choice -- zero reads as false/0, which makes DCP abandon
 * whatever it was asking for rather than proceed on a value this driver
 * never supplied -- and the decline is counted so the failure is visible
 * rather than silent.
 */
int asi_dcp_dcpep_runtime_call(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    const void *input, uint32_t input_len, uint32_t output_len,
    uint8_t *output, size_t output_capacity);

int asi_dcp_dcpep_runtime_call_build(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    uint32_t input_len, uint32_t output_len, uint8_t *output,
    size_t output_capacity, asi_dcp_dcpep_runtime_input_builder builder,
    void *builder_opaque);

/*
 * Service at most one message while no AP call is outstanding.  D589/D592
 * are asynchronous callbacks: on a polling-only platform they may arrive
 * after A408's ACK, when dcpep_runtime_call_common() is no longer pumping the
 * mailbox.  The PASSIVE display owner calls this entry until its exact swap
 * reaches a terminal state.  It never waits and never consumes an ACK as a
 * callback; stale/unmodelled messages follow the governing ignore-and-log
 * rule above.
 */
int asi_dcp_dcpep_runtime_poll(
    struct asi_dcp_dcpep_runtime *runtime);

void asi_dcp_dcpep_runtime_stop(
    struct asi_dcp_dcpep_runtime *runtime);

#endif
