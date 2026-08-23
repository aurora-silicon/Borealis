/* SPDX-License-Identifier: MIT */

#include "agx_publication_coordinator.h"
#include "../../../AppleRtkit/AppleAscCore.h"
#include "../../../AppleRtkit/AppleRtkitRuntimeCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct ntasi_agx_publication_coordinator_transaction
    publication_workspace;
#define ntasi_agx_publication_coordinator_prepare(...) \
    ntasi_agx_publication_coordinator_prepare(          \
        __VA_ARGS__, &publication_workspace)
#define ntasi_agx_publication_coordinator_consume_irreversible(...) \
    ntasi_agx_publication_coordinator_consume_irreversible(          \
        __VA_ARGS__, &publication_workspace)

struct fixture {
    struct ntasi_agx_submission_shadow_ring shadow;
    struct ntasi_agx_submission_ring_live rings;
    struct ntasi_agx_run_cmdqueue_publication publications[3];
    struct ntasi_agx_pipe_channel_live channels[3];
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_publication_owner_live owner;
    uint8_t *ring[3];
    uint8_t *ring_state[3];
    uint8_t *channel_ring[3];
    uint8_t *channel_state[3];
};

struct platform_log {
    enum ntasi_agx_publication_boundary items[64];
    uint32_t count;
    uint32_t fail_call;
    uint32_t progress_call;
    struct fixture *progress_fixture;
    bool failed;
};

struct transport_log {
    int results[NTASI_AGX_TRANSPORT_PIPE_COUNT];
    uint32_t count;
};

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static uint32_t load_u32(const uint8_t *p)
{
    return *(const uint32_t *)(const void *)p;
}

static uint64_t load_u64(const uint8_t *p)
{
    return *(const uint64_t *)(const void *)p;
}

static void store_u32(uint8_t *p, uint32_t value)
{
    *(uint32_t *)(void *)p = value;
}

static void store_u64(uint8_t *p, uint64_t value)
{
    *(uint64_t *)(void *)p = value;
}

static int boundary(void *context,
                    enum ntasi_agx_publication_boundary item,
                    uint8_t pipe_mask)
{
    struct platform_log *log = context;

    check(pipe_mask == (NTASI_AGX_QUEUE_PIPE_VERTEX_BIT |
                        NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT),
          "platform receives exact active pipe mask");
    check(log->count < 64u, "platform log capacity");
    log->items[log->count++] = item;
    if (log->progress_fixture != NULL &&
        log->count == log->progress_call) {
        uint32_t pipe;

        for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
            uint8_t *state = log->progress_fixture->channel_state[pipe];

            if (state != NULL) {
                uint32_t rptr = load_u32(
                    state + NTASI_AGX_CHANSTATE_RPTR);

                store_u32(state + NTASI_AGX_CHANSTATE_RPTR, rptr + 1u);
            }
        }
    }
    if (!log->failed && log->fail_call != 0 &&
        log->count == log->fail_call) {
        log->failed = true;
        return -1;
    }
    return 0;
}

static enum ntasi_agx_transport_send_result transport_send(
    void *context, uint8_t endpoint, uint64_t message)
{
    struct transport_log *log = context;
    int result;

    check(log->count < NTASI_AGX_TRANSPORT_PIPE_COUNT,
          "transport log capacity");
    check(endpoint == NTASI_AGX_EP_DOORBELL && message != 0,
          "transport receives exact nonzero doorbell");
    result = log->results[log->count++];
    return ntasi_agx_transport_classify_apple_asc_send_result(result);
}

static struct ntasi_agx_transport_identity transport_identity(
    const struct fixture *fixture)
{
    struct ntasi_agx_transport_identity identity;

    memset(&identity, 0, sizeof(identity));
    identity.token = fixture->shadow.token;
    identity.queue_id = fixture->shadow.queue_id;
    identity.queue_generation = fixture->shadow.queue_generation;
    identity.pipe_mask = fixture->shadow.pipe_mask;
    identity.priority = fixture->publications[0].priority;
    return identity;
}

static void fixture_init(struct fixture *fixture)
{
    uint32_t owner_slot;
    uint32_t pipe;

    memset(fixture, 0, sizeof(*fixture));
    fixture->shadow.token = UINT64_C(0x123456789abcdef0);
    fixture->shadow.queue_id = 9;
    fixture->shadow.queue_generation = 4;
    fixture->shadow.pipe_mask = NTASI_AGX_QUEUE_PIPE_VERTEX_BIT |
                                NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT;
    fixture->shadow.count[0] = 1;
    fixture->shadow.end_wptr[0] = 6;
    fixture->shadow.entries[0][0].ring_index = 5;
    fixture->shadow.entries[0][0].work_dva =
        UINT64_C(0xffffffa000010000);
    fixture->shadow.count[2] = 1;
    fixture->shadow.end_wptr[2] = 10;
    fixture->shadow.entries[2][0].ring_index = 9;
    fixture->shadow.entries[2][0].work_dva =
        UINT64_C(0xffffffa000020000);

    fixture->rings.queue_id = fixture->shadow.queue_id;
    fixture->rings.queue_generation = fixture->shadow.queue_generation;
    for (pipe = 0; pipe < 3u; pipe++) {
        fixture->ring[pipe] = calloc(1, NTASI_AGX_G14X_RING_BYTES);
        fixture->ring_state[pipe] =
            calloc(1, NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE);
        check(fixture->ring[pipe] != NULL &&
                  fixture->ring_state[pipe] != NULL,
              "allocate persistent ring fixture");
        fixture->rings.ring[pipe].data = fixture->ring[pipe];
        fixture->rings.ring[pipe].size = NTASI_AGX_G14X_RING_BYTES;
        fixture->rings.ring[pipe].dva =
            UINT64_C(0xffffffa100000000) + (uint64_t)pipe * 0x10000u;
        fixture->rings.ring_state[pipe].data = fixture->ring_state[pipe];
        fixture->rings.ring_state[pipe].size =
            NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE;
        fixture->rings.ring_state[pipe].dva =
            UINT64_C(0xffffffa200000000) + (uint64_t)pipe * 0x10000u;
    }
    store_u32(fixture->ring_state[0] + NTASI_AGX_G14X_RING_CPU_WPTR, 5);
    store_u32(fixture->ring_state[2] + NTASI_AGX_G14X_RING_CPU_WPTR, 9);
    store_u64(fixture->ring[0] + 5u * sizeof(uint64_t),
              UINT64_C(0x1111111111111110));
    store_u64(fixture->ring[2] + 9u * sizeof(uint64_t),
              UINT64_C(0x2222222222222220));

    for (pipe = 0; pipe < 3u; pipe++) {
        struct ntasi_agx_ring geometry;
        unsigned int channel;
        size_t extent;

        if ((fixture->shadow.pipe_mask & (1u << pipe)) == 0)
            continue;
        channel = 2u * 3u + pipe;
        check(ntasi_agx_channel_geom(
                  &ntasi_agx_ver_g14x, channel, &geometry, NULL) ==
                  NTASI_AGX_OK,
              "resolve pipe channel geometry");
        extent = (size_t)geometry.count * geometry.msg_size;
        fixture->channel_ring[pipe] = calloc(1, extent);
        fixture->channel_state[pipe] =
            calloc(1, NTASI_AGX_CHANSTATE_SIZE);
        check(fixture->channel_ring[pipe] != NULL &&
                  fixture->channel_state[pipe] != NULL,
              "allocate channel fixture");
        fixture->channels[pipe].channel = channel;
        fixture->channels[pipe].ring.data = fixture->channel_ring[pipe];
        fixture->channels[pipe].ring.size = extent;
        fixture->channels[pipe].ring.dva =
            UINT64_C(0xffffffa300000000) + (uint64_t)pipe * 0x10000u;
        fixture->channels[pipe].state.data = fixture->channel_state[pipe];
        fixture->channels[pipe].state.size = NTASI_AGX_CHANSTATE_SIZE;
        fixture->channels[pipe].state.dva =
            UINT64_C(0xffffffa400000000) + (uint64_t)pipe * 0x10000u;
        store_u32(fixture->channel_state[pipe] + NTASI_AGX_CHANSTATE_RPTR,
                  100u + pipe);
        store_u32(fixture->channel_state[pipe] + NTASI_AGX_CHANSTATE_WPTR,
                  7u + pipe);

        fixture->publications[pipe].token = fixture->shadow.token;
        fixture->publications[pipe].queue_id = fixture->shadow.queue_id;
        fixture->publications[pipe].queue_generation =
            fixture->shadow.queue_generation;
        fixture->publications[pipe].pipe = (uint8_t)pipe;
        fixture->publications[pipe].priority = 2;
        fixture->publications[pipe].cmdqueue_dva =
            UINT64_C(0xffffffa500000000) + (uint64_t)pipe * 0x10000u;
        fixture->publications[pipe].head =
            fixture->shadow.end_wptr[pipe];
        fixture->publications[pipe].event_number = 10u + pipe;
        fixture->publications[pipe].new_queue = true;
    }

    ntasi_agx_submission_owner_store_init(&fixture->owners);
    check(ntasi_agx_submission_owner_register(
              &fixture->owners, fixture->shadow.token,
              fixture->shadow.queue_id, fixture->shadow.queue_generation,
              &owner_slot) == NTASI_AGX_SUBMISSION_OWNER_OK &&
              ntasi_agx_submission_owner_arm(
                  &fixture->owners, owner_slot, fixture->shadow.token) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK,
          "install retained armed completion owner");
    fixture->owner.store = &fixture->owners;
    fixture->owner.slot = owner_slot;
    fixture->owner.completion_identity = (uintptr_t)fixture;
}

static void fixture_free(struct fixture *fixture)
{
    uint32_t pipe;

    for (pipe = 0; pipe < 3u; pipe++) {
        free(fixture->channel_state[pipe]);
        free(fixture->channel_ring[pipe]);
        free(fixture->ring_state[pipe]);
        free(fixture->ring[pipe]);
    }
    memset(fixture, 0, sizeof(*fixture));
}

static void test_stage_and_exact_rollback(void)
{
    struct ntasi_agx_publication_coordinator_transaction *transaction =
        malloc(sizeof(*transaction));
    struct ntasi_agx_publication_platform platform;
    struct platform_log log = {0};
    struct fixture fixture;
    static const enum ntasi_agx_publication_boundary expected[] = {
        NTASI_AGX_PUBLICATION_FLUSH_QUEUE_RINGS,
        NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
        NTASI_AGX_PUBLICATION_FLUSH_QUEUE_STATES,
        NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
        NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_RINGS,
        NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
        NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_STATES,
        NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
    };

    check(transaction != NULL, "allocate coordinator transaction");
    fixture_init(&fixture);
    platform.context = &log;
    platform.boundary = boundary;
    check(ntasi_agx_publication_coordinator_prepare(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              transaction) == NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "prepare complete publication coordinator");
    check(ntasi_agx_publication_coordinator_stage(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              &platform, transaction) ==
              NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "stage every pre-doorbell publication boundary");
    check(log.count == sizeof(expected) / sizeof(expected[0]) &&
              memcmp(log.items, expected, sizeof(expected)) == 0,
          "flush and release boundaries occur in exact order");
    check(load_u64(fixture.ring[0] + 5u * sizeof(uint64_t)) ==
                  fixture.shadow.entries[0][0].work_dva &&
              load_u64(fixture.ring[2] + 9u * sizeof(uint64_t)) ==
                  fixture.shadow.entries[2][0].work_dva &&
              load_u32(fixture.ring_state[0] +
                       NTASI_AGX_G14X_RING_CPU_WPTR) == 6u &&
              load_u32(fixture.channel_state[0] +
                       NTASI_AGX_CHANSTATE_WPTR) == 8u &&
              load_u32(fixture.channel_state[2] +
                       NTASI_AGX_CHANSTATE_WPTR) == 10u,
          "stage publishes ring and channel pointers after their entries");
    check(ntasi_agx_publication_coordinator_rollback(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              &platform, transaction) ==
              NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "rollback complete pre-doorbell transaction");
    check(load_u64(fixture.ring[0] + 5u * sizeof(uint64_t)) ==
                  UINT64_C(0x1111111111111110) &&
              load_u64(fixture.ring[2] + 9u * sizeof(uint64_t)) ==
                  UINT64_C(0x2222222222222220) &&
              load_u32(fixture.ring_state[0] +
                       NTASI_AGX_G14X_RING_CPU_WPTR) == 5u &&
              load_u32(fixture.channel_state[0] +
                       NTASI_AGX_CHANSTATE_WPTR) == 7u &&
              load_u32(fixture.channel_state[2] +
                       NTASI_AGX_CHANSTATE_WPTR) == 9u,
          "rollback restores every exact prior byte and pointer");
    check(ntasi_agx_publication_coordinator_abort(
              &fixture.owner, transaction) ==
              NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "abort restored coordinator record");
    fixture_free(&fixture);
    free(transaction);
}

static void test_failure_rolls_back_before_doorbell(void)
{
    uint32_t fail_call;

    /* The successful stage has eight platform boundaries.  Inject a
     * one-shot failure at every one, including all four release barriers. */
    for (fail_call = 1; fail_call <= 8u; fail_call++) {
        struct ntasi_agx_publication_coordinator_transaction *transaction =
            malloc(sizeof(*transaction));
        struct ntasi_agx_publication_platform platform;
        struct platform_log log = {.fail_call = fail_call};
        struct fixture fixture;

        check(transaction != NULL, "allocate failure coordinator");
        fixture_init(&fixture);
        platform.context = &log;
        platform.boundary = boundary;
        check(ntasi_agx_publication_coordinator_prepare(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  transaction) == NTASI_AGX_PUBLICATION_COORDINATOR_OK,
              "prepare failure coordinator");
        check(ntasi_agx_publication_coordinator_stage(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  &platform, transaction) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_ERR_PLATFORM,
              "every injected pre-doorbell boundary failure is reported");
        check(load_u64(fixture.ring[0] + 5u * sizeof(uint64_t)) ==
                      UINT64_C(0x1111111111111110) &&
                  load_u64(fixture.ring[2] + 9u * sizeof(uint64_t)) ==
                      UINT64_C(0x2222222222222220) &&
                  load_u32(fixture.ring_state[0] +
                           NTASI_AGX_G14X_RING_CPU_WPTR) == 5u &&
                  load_u32(fixture.ring_state[2] +
                           NTASI_AGX_G14X_RING_CPU_WPTR) == 9u &&
                  load_u32(fixture.channel_state[0] +
                           NTASI_AGX_CHANSTATE_WPTR) == 7u &&
                  load_u32(fixture.channel_state[2] +
                           NTASI_AGX_CHANSTATE_WPTR) == 9u,
              "every stage failure automatically restores all backing");
        check(ntasi_agx_publication_coordinator_abort(
                  &fixture.owner, transaction) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK,
              "failed stage remains cleanly abortable");
        fixture_free(&fixture);
        free(transaction);
    }
}

static void test_firmware_consumer_progress_is_not_stale(void)
{
    struct ntasi_agx_publication_coordinator_transaction *transaction =
        malloc(sizeof(*transaction));
    struct ntasi_agx_publication_platform platform;
    struct fixture fixture;
    struct platform_log log = {0};

    check(transaction != NULL, "allocate consumer-progress coordinator");
    fixture_init(&fixture);
    /* Call six is the release barrier after channel entries are written and
     * before their wptrs advance. Firmware can retire older messages in this
     * window while publication is still reversible. */
    log.progress_call = 6u;
    log.progress_fixture = &fixture;
    platform.context = &log;
    platform.boundary = boundary;
    check(ntasi_agx_publication_coordinator_prepare(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              transaction) == NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_publication_coordinator_stage(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  &platform, transaction) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "firmware rptr progress during staging is not stale");
    store_u32(fixture.channel_state[0] + NTASI_AGX_CHANSTATE_RPTR,
              load_u32(fixture.channel_state[0] +
                       NTASI_AGX_CHANSTATE_RPTR) + 1u);
    store_u32(fixture.channel_state[2] + NTASI_AGX_CHANSTATE_RPTR,
              load_u32(fixture.channel_state[2] +
                       NTASI_AGX_CHANSTATE_RPTR) + 1u);
    check(ntasi_agx_publication_coordinator_rollback(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              &platform, transaction) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_publication_coordinator_abort(
                  &fixture.owner, transaction) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "firmware rptr progress during rollback stays reversible");
    fixture_free(&fixture);
    free(transaction);
}

static void test_owner_and_channel_staleness(void)
{
    struct ntasi_agx_publication_coordinator_transaction *transaction =
        malloc(sizeof(*transaction));
    struct fixture fixture;

    check(transaction != NULL, "allocate stale coordinator");
    fixture_init(&fixture);
    fixture.owner.completion_identity++;
    check(ntasi_agx_publication_coordinator_prepare(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              transaction) == NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "prepare pins nonzero completion identity");
    fixture.owner.completion_identity++;
    check(ntasi_agx_publication_coordinator_abort(
              &fixture.owner, transaction) ==
              NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STALE,
          "replacement completion identity cannot consume transaction");
    fixture.owner.completion_identity--;
    check(ntasi_agx_publication_coordinator_abort(
              &fixture.owner, transaction) ==
              NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "exact completion identity can abort");

    fixture.publications[1].token = fixture.shadow.token;
    check(ntasi_agx_publication_coordinator_prepare(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              transaction) == NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL,
          "inactive pipe publication must remain exactly zero");
    fixture_free(&fixture);
    free(transaction);
}

static void test_rollback_is_retryable(void)
{
    uint32_t rollback_call;

    /* Rollback has seven visibility boundaries: channel state/ring/barrier,
     * queue state/barrier, then queue ring/barrier.  Fail and retry each. */
    for (rollback_call = 1; rollback_call <= 7u; rollback_call++) {
        struct ntasi_agx_publication_coordinator_transaction *transaction =
            malloc(sizeof(*transaction));
        struct ntasi_agx_publication_platform platform;
        struct platform_log log = {0};
        struct fixture fixture;

        check(transaction != NULL,
              "allocate retryable rollback coordinator");
        fixture_init(&fixture);
        platform.context = &log;
        platform.boundary = boundary;
        check(ntasi_agx_publication_coordinator_prepare(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  transaction) == NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
                  ntasi_agx_publication_coordinator_stage(
                      &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                      fixture.publications, fixture.channels, &fixture.owner,
                      &platform, transaction) ==
                      NTASI_AGX_PUBLICATION_COORDINATOR_OK,
              "stage retryable rollback fixture");
        log.fail_call = log.count + rollback_call;
        check(ntasi_agx_publication_coordinator_rollback(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  &platform, transaction) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK,
              "every rollback visibility failure retains its retry cursor");
        check(ntasi_agx_publication_coordinator_rollback(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  &platform, transaction) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
                  load_u64(fixture.ring[0] + 5u * sizeof(uint64_t)) ==
                      UINT64_C(0x1111111111111110) &&
                  load_u64(fixture.ring[2] + 9u * sizeof(uint64_t)) ==
                      UINT64_C(0x2222222222222220) &&
                  load_u32(fixture.ring_state[0] +
                           NTASI_AGX_G14X_RING_CPU_WPTR) == 5u &&
                  load_u32(fixture.ring_state[2] +
                           NTASI_AGX_G14X_RING_CPU_WPTR) == 9u &&
                  load_u32(fixture.channel_state[0] +
                           NTASI_AGX_CHANSTATE_WPTR) == 7u &&
                  load_u32(fixture.channel_state[2] +
                           NTASI_AGX_CHANSTATE_WPTR) == 9u,
              "retry replays missed visibility work and restores backing");
        check(ntasi_agx_publication_coordinator_abort(
                  &fixture.owner, transaction) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK,
              "retry-restored transaction aborts cleanly");
        fixture_free(&fixture);
        free(transaction);
    }
}

static void test_irreversible_transport_consumes_without_rollback(void)
{
    struct ntasi_agx_publication_coordinator_transaction *publication =
        malloc(sizeof(*publication));
    struct ntasi_agx_publication_coordinator_transaction snapshot;
    struct ntasi_agx_transport_transaction transport;
    struct ntasi_agx_transport_identity identity;
    struct ntasi_agx_publication_platform publication_platform;
    struct ntasi_agx_transport_platform transport_platform;
    struct platform_log boundaries = {0};
    struct transport_log sends = {0};
    struct fixture fixture;
    const uint8_t zero[sizeof(*publication)] = {0};

    check(publication != NULL, "allocate irreversible coordinator");
    fixture_init(&fixture);
    publication_platform.context = &boundaries;
    publication_platform.boundary = boundary;
    transport_platform.context = &sends;
    transport_platform.send = transport_send;
    identity = transport_identity(&fixture);

    check(ntasi_agx_publication_coordinator_prepare(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              publication) == NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_publication_coordinator_stage(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  &publication_platform, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_transport_prepare(&identity, &transport) ==
                  NTASI_AGX_TRANSPORT_OK,
          "stage publication before direct ASC timeout");
    sends.results[0] = NTASI_ASC_ERR_SEND_TIMEOUT;
    check(ntasi_agx_transport_commit(
              &identity, &transport_platform, &transport) ==
                  NTASI_AGX_TRANSPORT_ERR_PLATFORM &&
              ntasi_agx_transport_can_rollback(&identity, &transport),
          "pre-write ASC timeout leaves transport rollback-safe");
    snapshot = *publication;
    check(ntasi_agx_publication_coordinator_consume_irreversible(
              &fixture.owner, &identity, &transport, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_ERR_TRANSPORT &&
              memcmp(publication, &snapshot, sizeof(snapshot)) == 0,
          "rollback-safe transport cannot consume publication metadata");
    check(ntasi_agx_publication_coordinator_rollback(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              &publication_platform, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_publication_coordinator_abort(
                  &fixture.owner, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "pre-write timeout retains exact publication rollback path");

    memset(&boundaries, 0, sizeof(boundaries));
    memset(&sends, 0, sizeof(sends));
    check(ntasi_agx_publication_coordinator_prepare(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              publication) == NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_publication_coordinator_stage(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  &publication_platform, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_transport_prepare(&identity, &transport) ==
                  NTASI_AGX_TRANSPORT_OK &&
              ntasi_agx_transport_commit(
                  &identity, &transport_platform, &transport) ==
                  NTASI_AGX_TRANSPORT_OK,
          "commit exact accepted transport after publication stage");
    check(boundaries.count == 8u && sends.count == 2u,
          "stage and transport perform only their expected callbacks");
    check(ntasi_agx_publication_coordinator_consume_irreversible(
              &fixture.owner, &identity, &transport, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              memcmp(publication, zero, sizeof(*publication)) == 0 &&
              boundaries.count == 8u && sends.count == 2u,
          "irreversible consume clears metadata without platform I/O");
    check(load_u32(fixture.ring_state[0] +
                   NTASI_AGX_G14X_RING_CPU_WPTR) == 6u,
          "irreversible consume leaves staged producer pointer live");

    fixture_free(&fixture);
    fixture_init(&fixture);
    identity = transport_identity(&fixture);
    memset(&boundaries, 0, sizeof(boundaries));
    memset(&sends, 0, sizeof(sends));
    sends.results[1] = NTASI_ASC_ERR_SEND_TIMEOUT;
    check(ntasi_agx_publication_coordinator_prepare(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              publication) == NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_publication_coordinator_stage(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  &publication_platform, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_transport_prepare(&identity, &transport) ==
                  NTASI_AGX_TRANSPORT_OK &&
              ntasi_agx_transport_commit(
                  &identity, &transport_platform, &transport) ==
                  NTASI_AGX_TRANSPORT_ERR_PLATFORM &&
              transport.state == NTASI_AGX_TRANSPORT_PREPARED &&
              transport.sent_pipe_mask == NTASI_AGX_QUEUE_PIPE_VERTEX_BIT &&
              ntasi_agx_transport_is_irreversible(&identity, &transport) &&
              !ntasi_agx_transport_can_rollback(&identity, &transport),
          "inter-pipe FULL retains an irreversible accepted prefix");
    check(ntasi_agx_publication_coordinator_consume_irreversible(
              &fixture.owner, &identity, &transport, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              memcmp(publication, zero, sizeof(*publication)) == 0,
          "accepted prefix consumes backing metadata without rollback");

    fixture_free(&fixture);
    fixture_init(&fixture);
    identity = transport_identity(&fixture);
    memset(&boundaries, 0, sizeof(boundaries));
    memset(&sends, 0, sizeof(sends));
    check(ntasi_agx_publication_coordinator_prepare(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              publication) == NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_publication_coordinator_stage(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  &publication_platform, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_transport_prepare(&identity, &transport) ==
                  NTASI_AGX_TRANSPORT_OK,
          "stage generic transport error fixture");
    sends.results[0] = NTASI_RTKIT_RUNTIME_ERR_TRANSPORT;
    check(ntasi_agx_transport_commit(
              &identity, &transport_platform, &transport) ==
                  NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE &&
              transport.uncertain_pipe_mask == 1u &&
              !ntasi_agx_transport_can_rollback(&identity, &transport) &&
              ntasi_agx_publication_coordinator_consume_irreversible(
                  &fixture.owner, &identity, &transport, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "generic transport error stays unknown and consumes without rollback");

    fixture_free(&fixture);
    fixture_init(&fixture);
    identity = transport_identity(&fixture);
    memset(&boundaries, 0, sizeof(boundaries));
    memset(&sends, 0, sizeof(sends));
    check(ntasi_agx_publication_coordinator_prepare(
              &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
              fixture.publications, fixture.channels, &fixture.owner,
              publication) == NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_publication_coordinator_stage(
                  &ntasi_agx_ver_g14x, &fixture.shadow, &fixture.rings,
                  fixture.publications, fixture.channels, &fixture.owner,
                  &publication_platform, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
              ntasi_agx_transport_prepare(&identity, &transport) ==
                  NTASI_AGX_TRANSPORT_OK &&
              ntasi_agx_transport_commit(
                  &identity, &transport_platform, &transport) ==
                  NTASI_AGX_TRANSPORT_OK,
          "stage atomic irreversible consume fixture");
    snapshot = *publication;
    identity.queue_id++;
    check(ntasi_agx_publication_coordinator_consume_irreversible(
              &fixture.owner, &identity, &transport, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STALE &&
              memcmp(publication, &snapshot, sizeof(snapshot)) == 0,
          "mismatched transport identity cannot consume publication");
    identity.queue_id--;
    publication->channels[2].state ^= UINT8_C(0xff);
    snapshot = *publication;
    check(ntasi_agx_publication_coordinator_consume_irreversible(
              &fixture.owner, &identity, &transport, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL &&
              memcmp(publication, &snapshot, sizeof(snapshot)) == 0,
          "late child corruption cannot partially consume coordinator");
    publication->channels[2].state ^= UINT8_C(0xff);
    check(ntasi_agx_publication_coordinator_consume_irreversible(
              &fixture.owner, &identity, &transport, publication) ==
                  NTASI_AGX_PUBLICATION_COORDINATOR_OK,
          "restored exact child state consumes atomically");

    fixture_free(&fixture);
    free(publication);
}

int main(void)
{
    test_stage_and_exact_rollback();
    test_failure_rolls_back_before_doorbell();
    test_firmware_consumer_progress_is_not_stale();
    test_owner_and_channel_staleness();
    test_rollback_is_retryable();
    test_irreversible_transport_consumes_without_rollback();
    printf("agx-publication-coordinator: exact pre-doorbell transaction passed\n");
    return 0;
}
