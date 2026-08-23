/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_event_drain.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fixture {
    struct ntasi_agx_event_channel_live live;
    uint8_t *ring;
    uint8_t *state;
    uint8_t *stamps;
    size_t ring_extent;
};

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static uint32_t load_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void fixture_init(struct fixture *fixture)
{
    struct ntasi_agx_ring geometry;
    unsigned int subrings = 0;

    memset(fixture, 0, sizeof(*fixture));
    check(ntasi_agx_channel_geom(
              &ntasi_agx_ver_g14x, NTASI_AGX_CHAN_EVENT, &geometry,
              &subrings) == NTASI_AGX_OK &&
              subrings == 1u &&
              geometry.count == NTASI_AGX_EVENT_DRAIN_RING_COUNT &&
              geometry.msg_size == NTASI_AGX_EVENT_MSG_SIZE,
          "source-pinned Event-channel geometry");
    fixture->ring_extent = (size_t)geometry.count * geometry.msg_size;
    fixture->ring = calloc(1, fixture->ring_extent);
    fixture->state = calloc(1, NTASI_AGX_CHANSTATE_SIZE);
    fixture->stamps = calloc(1, NTASI_AGX_EVENT_ARRAY_SIZE);
    check(fixture->ring != NULL && fixture->state != NULL &&
              fixture->stamps != NULL,
          "allocate Event-channel fixture");
    fixture->live.channel = NTASI_AGX_CHAN_EVENT;
    fixture->live.ring.data = fixture->ring;
    fixture->live.ring.size = fixture->ring_extent;
    fixture->live.ring.dva = UINT64_C(0xffffffa500000000);
    fixture->live.state.data = fixture->state;
    fixture->live.state.size = NTASI_AGX_CHANSTATE_SIZE;
    fixture->live.state.dva = UINT64_C(0xffffffa600000000);
    fixture->live.firmware_stamps.data = fixture->stamps;
    fixture->live.firmware_stamps.size = NTASI_AGX_EVENT_ARRAY_SIZE;
    fixture->live.firmware_stamps.dva = UINT64_C(0xffffffa700000000);
}

static void fixture_free(struct fixture *fixture)
{
    free(fixture->stamps);
    free(fixture->state);
    free(fixture->ring);
    memset(fixture, 0, sizeof(*fixture));
}

static uint8_t *entry(struct fixture *fixture, uint32_t index)
{
    return fixture->ring + (size_t)index * NTASI_AGX_EVENT_MSG_SIZE;
}

static void set_flag(uint8_t *message, uint8_t a, uint8_t b, uint8_t c)
{
    memset(message, 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(message, NTASI_AGX_EVENT_FLAG);
    store_u32le(message + 0x04u, UINT32_C(1) << a);
    store_u32le(message + 0x08u, UINT32_C(1) << (b - 32u));
    store_u32le(message + 0x10u, UINT32_C(1) << (c - 96u));
}

static void set_timeout(uint8_t *message, int32_t slot)
{
    memset(message, 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(message, NTASI_AGX_EVENT_TIMEOUT);
    store_u32le(message + 0x0cu, (uint32_t)slot);
}

static void expectation_init(
    struct ntasi_agx_event_completion_expectation *expectation,
    uint8_t slot, uint32_t target)
{
    memset(expectation, 0, sizeof(*expectation));
    expectation->token = UINT64_C(0x1122334455667788);
    expectation->queue_id = 9;
    expectation->queue_generation = 4;
    expectation->target_stamp = target;
    expectation->event_slot = slot;
}

static void test_flag_wrap_progress_rollback_commit(void)
{
    struct ntasi_agx_event_drain_transaction transaction;
    struct ntasi_agx_event_completion_expectation expectation;
    struct ntasi_agx_event_completion_match match;
    struct fixture fixture;

    fixture_init(&fixture);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 0xffu);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 1u);
    set_flag(entry(&fixture, 0xffu), 2u, 63u, 127u);
    store_u32le(fixture.stamps + 2u * 4u, UINT32_C(0x02000300));
    store_u32le(fixture.stamps + 63u * 4u, UINT32_C(0x3f000700));
    store_u32le(fixture.stamps + 127u * 4u, UINT32_C(0x7f000900));
    memset(&transaction, 0xa5, sizeof(transaction));

    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "prepare wrapped Event entry");
    check(transaction.before_rptr == 0xffu &&
              transaction.after_rptr == 0u &&
              transaction.pending_count == 2u &&
              transaction.ring_was_full == 0u &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 0xffu,
          "prepare snapshots wrap without consuming");
    check(ntasi_agx_event_drain_interpret(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              transaction.result.kind == NTASI_AGX_EVENT_FLAG &&
              transaction.result.fired_count == 3u &&
              transaction.result.fired_slot[0] == 2u &&
              transaction.result.fired_slot[1] == 63u &&
              transaction.result.fired_slot[2] == 127u &&
              transaction.result.observed_stamp[1] ==
                  UINT32_C(0x3f000700),
          "interpret sorted firing bitmap and stamp snapshots");

    expectation_init(&expectation, 63u, UINT32_C(0x3f000600));
    memset(&match, 0x5a, sizeof(match));
    check(ntasi_agx_event_drain_match_completion(
              &transaction, &expectation, &match) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              match.token == expectation.token &&
              match.queue_id == expectation.queue_id &&
              match.queue_generation == expectation.queue_generation &&
              match.event_slot == 63u && match.fired == 1u &&
              match.reached == 1u &&
              match.observed_stamp == UINT32_C(0x3f000700),
          "match exact logical identity to reached fired stamp");
    expectation.target_stamp = UINT32_C(0x3f000800);
    check(ntasi_agx_event_drain_match_completion(
              &transaction, &expectation, &match) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              match.fired == 1u && match.reached == 0u,
          "fired stamp below target stays incomplete");
    expectation.event_slot = 5u;
    check(ntasi_agx_event_drain_match_completion(
              &transaction, &expectation, &match) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              match.fired == 0u && match.reached == 0u &&
              match.observed_stamp == 0u,
          "unfired expectation remains explicit and mutation-free");

    /* Firmware is the producer and may legally extend wptr while the host
     * interprets the unchanged head entry. */
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 2u);
    check(ntasi_agx_event_drain_advance(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 0u,
          "accept monotonic firmware wptr progress and publish only rptr");
    check(ntasi_agx_event_drain_rollback(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 0xffu,
          "rollback restores rptr while producer image is unchanged");
    check(ntasi_agx_event_drain_advance(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_commit(&transaction) ==
                  NTASI_AGX_EVENT_DRAIN_OK,
          "re-advance and commit consumed Event entry");
    {
        const uint8_t zero[sizeof(transaction)] = {0};

        check(memcmp(&transaction, zero, sizeof(transaction)) == 0,
              "commit clears drain ownership");
    }
    fixture_free(&fixture);
}

static void test_full_empty_and_pointer_failures(void)
{
    struct ntasi_agx_event_drain_transaction transaction;
    struct ntasi_agx_event_drain_transaction before;
    struct fixture fixture;

    fixture_init(&fixture);
    memset(&transaction, 0x3c, sizeof(transaction));
    before = transaction;
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 17u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 17u);
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_EMPTY &&
              memcmp(&transaction, &before, sizeof(transaction)) == 0,
          "empty RX ring rejects without transaction mutation");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 0x100u);
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_STALE &&
              memcmp(&transaction, &before, sizeof(transaction)) == 0,
          "out-of-range rptr rejects atomically");

    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 5u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 4u);
    set_flag(entry(&fixture, 5u), 1u, 32u, 96u);
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              transaction.pending_count == 0xffu &&
              transaction.ring_was_full == 1u,
          "full RX ring remains drainable and is recorded exactly");
    check(ntasi_agx_event_drain_abort(&transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "full-ring prepared snapshot aborts without rptr change");
    fixture_free(&fixture);
}

static void test_identity_tamper_and_monotonicity(void)
{
    struct ntasi_agx_event_drain_transaction transaction;
    struct fixture fixture;
    uint8_t *message;

    fixture_init(&fixture);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 10u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 20u);
    message = entry(&fixture, 10u);
    set_flag(message, 4u, 40u, 100u);
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "prepare tamper transaction");
    message[4] ^= 1u;
    check(ntasi_agx_event_drain_interpret(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_TAMPER &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 10u,
          "changed inbound message rejects before interpretation or rptr");
    message[4] ^= 1u;
    fixture.live.ring.dva += UINT64_C(0x10000);
    check(ntasi_agx_event_drain_interpret(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_ERR_STALE,
          "replacement backing identity rejects interpretation");
    fixture.live.ring.dva -= UINT64_C(0x10000);
    check(ntasi_agx_event_drain_interpret(
              &ntasi_agx_ver_g14_13_2, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_ERR_VERSION,
          "changed firmware ABI identity rejects interpretation");
    check(ntasi_agx_event_drain_interpret(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "interpret restored exact image");

    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 15u);
    check(ntasi_agx_event_drain_advance(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_STALE &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 10u,
          "producer wptr regression rejects without rptr publication");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 21u);
    check(ntasi_agx_event_drain_advance(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "producer wptr advance remains valid");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 22u);
    check(ntasi_agx_event_drain_rollback(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_STALE &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 11u,
          "producer progress after rptr publication forbids rollback");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 21u);
    message[8] ^= 1u;
    check(ntasi_agx_event_drain_rollback(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_TAMPER &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 11u,
          "reused consumed entry forbids rollback");
    fixture_free(&fixture);
}

static void test_decode_and_completion_identity_guards(void)
{
    struct ntasi_agx_event_drain_transaction transaction;
    struct ntasi_agx_event_completion_expectation expectation;
    struct ntasi_agx_event_completion_match match;
    struct ntasi_agx_event_completion_match before;
    struct fixture fixture;
    uint8_t *message;

    fixture_init(&fixture);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 3u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 4u);
    message = entry(&fixture, 3u);
    memset(message, 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(message, NTASI_AGX_EVENT_TIMEOUT);
    store_u32le(message + 0x04u, UINT32_C(0x89abcdef));
    store_u32le(message + 0x08u, UINT32_C(0x01234567));
    store_u32le(message + 0x0cu, UINT32_C(0xfffffffd));
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              transaction.result.kind == NTASI_AGX_EVENT_TIMEOUT &&
              transaction.result.timeout_counter == UINT32_C(0x89abcdef) &&
              transaction.result.timeout_unk == UINT32_C(0x01234567) &&
              transaction.result.timeout_slot == -3,
          "decode source-pinned Timeout payload");

    expectation_init(&expectation, 7u, UINT32_C(0x07000100));
    memset(&match, 0x6d, sizeof(match));
    before = match;
    expectation.queue_generation = 0;
    check(ntasi_agx_event_drain_match_completion(
              &transaction, &expectation, &match) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT &&
              memcmp(&match, &before, sizeof(match)) == 0,
          "zero queue generation rejects without match mutation");
    expectation.queue_generation = 4;
    expectation.token = 0;
    check(ntasi_agx_event_drain_match_completion(
              &transaction, &expectation, &match) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT &&
              memcmp(&match, &before, sizeof(match)) == 0,
          "zero submission token rejects without match mutation");
    expectation.token = UINT64_C(0x1122334455667788);
    expectation.reserved[1] = 1u;
    check(ntasi_agx_event_drain_match_completion(
              &transaction, &expectation, &match) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT &&
              memcmp(&match, &before, sizeof(match)) == 0,
          "noncanonical completion identity rejects atomically");
    expectation.reserved[1] = 0;
    check(ntasi_agx_event_drain_match_completion(
              &transaction, &expectation, &match) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              match.token == expectation.token && match.fired == 0u,
          "non-Flag event cannot falsely complete logical submission");
    check(ntasi_agx_event_drain_abort(&transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "interpreted non-Flag event remains abortable before rptr");

    store_u32le(message, NTASI_AGX_EVENT_CHANNEL_ERROR);
    store_u32le(message + 0x04u, 1u);
    store_u32le(message + 0x08u, NTASI_AGX_PIPE_COMPUTE);
    store_u32le(message + 0x0cu, 7u);
    store_u32le(message + 0x10u, UINT32_C(0x07000200));
    store_u32le(fixture.stamps + 7u * NTASI_AGX_EVENT_STAMP_SIZE,
                UINT32_C(0x07000100));
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              transaction.result.kind == NTASI_AGX_EVENT_CHANNEL_ERROR &&
              transaction.result.fired_count == 1u &&
              transaction.result.fired_slot[0] == 7u &&
              transaction.result.observed_stamp[0] ==
                  UINT32_C(0x07000100) &&
              transaction.result.channel_observed_stamp ==
                  UINT32_C(0x07000100),
          "ChannelError snapshots the owning event stamp before rptr advance");
    check(ntasi_agx_event_drain_abort(&transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "interpreted ChannelError remains abortable before rptr");

    store_u32le(message + 0x0cu, NTASI_AGX_EVENT_SLOT_COUNT);
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_ERR_DECODE,
          "out-of-range ChannelError slot fails before stamp indexing");

    memset(message, 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(message, UINT32_C(0xdeadbeef));
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_DECODE &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 3u &&
              ntasi_agx_event_drain_abort(&transaction) ==
                  NTASI_AGX_EVENT_DRAIN_OK,
          "unknown Event message fails closed without consuming ring");
    fixture_free(&fixture);
}

static void test_backing_bounds_and_state_machine(void)
{
    struct ntasi_agx_event_drain_transaction transaction;
    struct ntasi_agx_event_drain_transaction before;
    struct fixture fixture;

    fixture_init(&fixture);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 1u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 2u);
    set_flag(entry(&fixture, 1u), 0u, 33u, 98u);
    memset(&transaction, 0x77, sizeof(transaction));
    before = transaction;
    fixture.live.ring.size--;
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT &&
              memcmp(&transaction, &before, sizeof(transaction)) == 0,
          "short ring extent rejects atomically");
    fixture.live.ring.size++;
    fixture.live.firmware_stamps.size--;
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT,
          "short stamp array rejects before indexing");
    fixture.live.firmware_stamps.size++;
    fixture.live.channel = NTASI_AGX_CHAN_STATS;
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT,
          "wrong channel identity rejects backing");
    fixture.live.channel = NTASI_AGX_CHAN_EVENT;
    memset(&transaction, 0, sizeof(transaction));
    check(ntasi_agx_event_drain_interpret(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_STATE &&
              ntasi_agx_event_drain_advance(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_STATE &&
              ntasi_agx_event_drain_rollback(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_STATE &&
              ntasi_agx_event_drain_commit(&transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_STATE &&
              ntasi_agx_event_drain_abort(&transaction) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_STATE,
          "empty transaction rejects every later stage");
    fixture_free(&fixture);
}

static void test_overlapping_consumers_reproduce_stale_advance(void)
{
    struct ntasi_agx_event_drain_transaction first;
    struct ntasi_agx_event_drain_transaction second;
    struct fixture fixture;

    fixture_init(&fixture);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 12u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 13u);
    set_flag(entry(&fixture, 12u), 3u, 35u, 99u);

    /* This is the exact shape produced when two non-serialized KMDF work-item
     * callbacks snapshot the same Event rptr before either publishes it. */
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &first) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_prepare(
                  &ntasi_agx_ver_g14x, &fixture.live, &second) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              first.before_rptr == second.before_rptr &&
              first.after_rptr == second.after_rptr &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &first) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &second) ==
                  NTASI_AGX_EVENT_DRAIN_OK,
          "overlapping consumers can prepare the same rptr snapshot");
    check(ntasi_agx_event_drain_advance(
              &ntasi_agx_ver_g14x, &fixture.live, &first) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 13u &&
              ntasi_agx_event_drain_advance(
                  &ntasi_agx_ver_g14x, &fixture.live, &second) ==
                  NTASI_AGX_EVENT_DRAIN_ERR_STALE &&
              NTASI_AGX_EVENT_DRAIN_ERR_STALE == -5 &&
              second.state == 2u && second.before_rptr == 12u &&
              second.after_rptr == 13u,
          "second overlapping advance is the observed numeric -5 stale");
    fixture_free(&fixture);
}

static void test_timeout_successor_requires_flag_and_target(void)
{
    struct ntasi_agx_event_drain_transaction transaction;
    struct ntasi_agx_event_timeout_sequence sequence;
    enum ntasi_agx_event_timeout_probe_result result;
    struct fixture fixture;
    uint32_t observed;
    uint32_t observed_pipe[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint8_t reached;
    const uint8_t slot = 9u;
    const uint32_t target = UINT32_C(0x09000300);

    fixture_init(&fixture);
    memset(&sequence, 0, sizeof(sequence));
    sequence.target_stamp[1] = target;
    sequence.event_slot[1] = slot;
    sequence.pipe_mask = UINT8_C(1) << 1;
    sequence.timeout_pipe = 1u;
    set_timeout(entry(&fixture, 42u), slot);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 42u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 43u);
    store_u32le(fixture.stamps + slot * 4u, target);
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "prepare exact held TIMEOUT head");
    check(ntasi_agx_event_drain_probe_timeout_sequence(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction, &sequence,
              &result, &observed, &reached, observed_pipe) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              result == NTASI_AGX_EVENT_TIMEOUT_WAIT && observed == 0u &&
              reached == 0u &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 42u,
          "reached stamp alone cannot supersede TIMEOUT");
    check(ntasi_agx_event_drain_abort(&transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "first grace poll aborts TIMEOUT snapshot");

    memset(entry(&fixture, 43u), 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(entry(&fixture, 43u), NTASI_AGX_EVENT_FLAG);
    store_u32le(entry(&fixture, 43u) + 4u,
                UINT32_C(1) << 8u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 44u);
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_probe_timeout_sequence(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction, &sequence,
              &result, &observed, &reached, observed_pipe) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              result == NTASI_AGX_EVENT_TIMEOUT_MISMATCH && observed == 0u,
          "adjacent Flag for another slot is terminal mismatch");
    check(ntasi_agx_event_drain_abort(&transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "mismatched successor leaves TIMEOUT abortable");

    memset(entry(&fixture, 43u), 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(entry(&fixture, 43u), NTASI_AGX_EVENT_FLAG);
    store_u32le(entry(&fixture, 43u) + 4u,
                UINT32_C(1) << slot);
    store_u32le(fixture.stamps + slot * 4u, target - 0x100u);
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_probe_timeout_sequence(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction, &sequence,
              &result, &observed, &reached, observed_pipe) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              result == NTASI_AGX_EVENT_TIMEOUT_WAIT &&
              observed == target - 0x100u,
          "same-slot Flag below exact target remains deferred");
    check(ntasi_agx_event_drain_abort(&transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "behind-target successor retries from a fresh acquire");
    store_u32le(fixture.stamps + slot * 4u, target);
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_probe_timeout_sequence(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction, &sequence,
              &result, &observed, &reached, observed_pipe) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              result == NTASI_AGX_EVENT_TIMEOUT_SUPERSEDED &&
              observed == target &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 42u,
          "only adjacent same-slot reached Flag supersedes read-only");
    check(ntasi_agx_event_drain_abort(&transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "timeout probe leaves original head abortable");

    /* `.304`: one render's sibling pipe Flag can precede the timed-out
     * pipe's Flag.  Both are accepted only through the exact record shape;
     * the timeout remains the owned head until its own reached Flag appears. */
    memset(&sequence, 0, sizeof(sequence));
    sequence.target_stamp[0] = UINT32_C(0x08000100);
    sequence.target_stamp[1] = target;
    sequence.event_slot[0] = 8u;
    sequence.event_slot[1] = slot;
    sequence.pipe_mask = (UINT8_C(1) << 0) | (UINT8_C(1) << 1);
    sequence.timeout_pipe = 1u;
    memset(entry(&fixture, 43u), 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(entry(&fixture, 43u), NTASI_AGX_EVENT_FLAG);
    store_u32le(entry(&fixture, 43u) + 4u,
                UINT32_C(1) << 8u);
    memset(entry(&fixture, 44u), 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(entry(&fixture, 44u), NTASI_AGX_EVENT_FLAG);
    store_u32le(entry(&fixture, 44u) + 4u,
                UINT32_C(1) << slot);
    store_u32le(fixture.stamps + 8u * 4u,
                sequence.target_stamp[0]);
    store_u32le(fixture.stamps + slot * 4u, target);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 45u);
    check(ntasi_agx_event_drain_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_interpret(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              ntasi_agx_event_drain_probe_timeout_sequence(
                  &ntasi_agx_ver_g14x, &fixture.live, &transaction,
                  &sequence, &result, &observed, &reached,
                  observed_pipe) ==
                  NTASI_AGX_EVENT_DRAIN_OK &&
              result == NTASI_AGX_EVENT_TIMEOUT_SUPERSEDED &&
              observed == target && reached == sequence.pipe_mask,
          "same-record sibling Flag may precede timed-out pipe Flag");
    check(ntasi_agx_event_drain_abort(&transaction) ==
              NTASI_AGX_EVENT_DRAIN_OK,
          "multi-pipe timeout proof leaves exact head abortable");
    fixture_free(&fixture);
}

int main(void)
{
    test_flag_wrap_progress_rollback_commit();
    test_full_empty_and_pointer_failures();
    test_identity_tamper_and_monotonicity();
    test_decode_and_completion_identity_guards();
    test_backing_bounds_and_state_machine();
    test_overlapping_consumers_reproduce_stale_advance();
    test_timeout_successor_requires_flag_and_target();
    printf("agx-event-drain: reversible Event RX drain passed\n");
    return 0;
}
