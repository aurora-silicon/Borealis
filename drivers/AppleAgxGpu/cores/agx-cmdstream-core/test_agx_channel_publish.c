/* SPDX-License-Identifier: MIT */

#include "agx_channel_publish.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fixture {
    struct ntasi_agx_pipe_channel_live live;
    uint8_t *ring;
    uint8_t *state;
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

static uint64_t load_u64le(const uint8_t *p)
{
    uint64_t value = 0;
    unsigned int i;

    for (i = 0; i < 8u; i++)
        value |= (uint64_t)p[i] << (i * 8u);
    return value;
}

static void store_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void fixture_init(struct fixture *fixture,
                         const struct ntasi_agx_ver *version,
                         uint8_t pipe, uint8_t priority)
{
    struct ntasi_agx_ring geometry;
    unsigned int channel = (unsigned int)priority * 3u + pipe;

    memset(fixture, 0, sizeof(*fixture));
    check(ntasi_agx_channel_geom(version, channel, &geometry, NULL) ==
              NTASI_AGX_OK,
          "fixture channel geometry");
    fixture->ring_extent =
        (size_t)geometry.count * (size_t)geometry.msg_size;
    fixture->ring = malloc(fixture->ring_extent);
    fixture->state = malloc(NTASI_AGX_CHANSTATE_SIZE);
    check(fixture->ring != NULL && fixture->state != NULL,
          "allocate channel fixture");
    memset(fixture->ring, 0xa5, fixture->ring_extent);
    memset(fixture->state, 0, NTASI_AGX_CHANSTATE_SIZE);
    fixture->live.channel = channel;
    fixture->live.ring.data = fixture->ring;
    fixture->live.ring.size = fixture->ring_extent;
    fixture->live.ring.dva = UINT64_C(0xffffffa300000000);
    fixture->live.state.data = fixture->state;
    fixture->live.state.size = NTASI_AGX_CHANSTATE_SIZE;
    fixture->live.state.dva = UINT64_C(0xffffffa400000000);
}

static void fixture_free(struct fixture *fixture)
{
    free(fixture->state);
    free(fixture->ring);
    memset(fixture, 0, sizeof(*fixture));
}

static void publication_init(
    struct ntasi_agx_run_cmdqueue_publication *publication,
    uint8_t pipe, uint8_t priority)
{
    memset(publication, 0, sizeof(*publication));
    publication->token = UINT64_C(0x1020304050607080);
    publication->queue_id = 7;
    publication->queue_generation = 11;
    publication->pipe = pipe;
    publication->priority = priority;
    publication->cmdqueue_dva = UINT64_C(0xffffffa000123450);
    publication->head = 0x4ffu;
    publication->event_number = 127u;
    publication->new_queue = true;
}

static void test_g14x_wrap_write_advance_rollback(void)
{
    struct ntasi_agx_channel_publish_transaction transaction;
    struct ntasi_agx_run_cmdqueue_publication publication;
    struct fixture fixture;
    uint8_t before[0x30];
    uint8_t expected[0x40];
    size_t expected_length = sizeof(expected);
    size_t offset = 0xffu * 0x30u;

    publication_init(&publication, NTASI_AGX_PIPE_COMPUTE, 3u);
    fixture_init(&fixture, &ntasi_agx_ver_g14x, publication.pipe,
                 publication.priority);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 0x42u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 0xffu);
    for (size_t i = 0; i < sizeof(before); i++)
        before[i] = (uint8_t)(0x80u + i);
    memcpy(fixture.ring + offset, before, sizeof(before));
    memset(&transaction, 0x5a, sizeof(transaction));

    check(ntasi_agx_channel_publish_prepare(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_OK,
          "prepare G14X wrapped pipe message");
    check(memcmp(fixture.ring + offset, before, sizeof(before)) == 0 &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 0xffu,
          "prepare changes no channel backing");
    check(transaction.channel == NTASI_AGX_CHAN_CL3 &&
              transaction.before_wptr == 0xffu &&
              transaction.after_wptr == 0u &&
              transaction.message_size == 0x30u,
          "prepare pins exact channel geometry and wrapped pointer");
    check(ntasi_agx_pack_run_cmdqueue(
              &ntasi_agx_ver_g14x, publication.pipe,
              publication.cmdqueue_dva, publication.head,
              publication.event_number, publication.new_queue, expected,
              &expected_length) == NTASI_AGX_OK && expected_length == 0x30u,
          "independently pack expected G14X message");

    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 0x43u);
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_OK,
          "write accepts firmware consumer progress after prepare");
    check(memcmp(fixture.ring + offset, expected, 0x30u) == 0 &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 0xffu,
          "write changes only selected ring entry");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 0x44u);
    check(ntasi_agx_channel_publish_advance(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 0u,
          "advance publishes wrapped write pointer only");
    check(ntasi_agx_channel_publish_rollback(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_OK,
          "rollback advanced message");
    check(memcmp(fixture.ring + offset, before, sizeof(before)) == 0 &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 0xffu,
          "rollback restores exact prior message and pointer");
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_OK &&
              ntasi_agx_channel_publish_advance(
                  &ntasi_agx_ver_g14x, &publication, &fixture.live,
                  &transaction) ==
                  NTASI_AGX_CHANNEL_PUBLISH_OK &&
              ntasi_agx_channel_publish_commit(&transaction) ==
                  NTASI_AGX_CHANNEL_PUBLISH_OK,
          "reapply and commit advanced message");
    {
        const uint8_t zero[sizeof(transaction)] = {0};

        check(memcmp(&transaction, zero, sizeof(transaction)) == 0,
              "commit clears transaction ownership");
    }
    fixture_free(&fixture);
}

static void test_g14_wide_message_and_written_rollback(void)
{
    struct ntasi_agx_channel_publish_transaction transaction;
    struct ntasi_agx_run_cmdqueue_publication publication;
    struct fixture fixture;
    uint8_t before[0x40];
    size_t offset = 7u * 0x40u;

    publication_init(&publication, NTASI_AGX_PIPE_VERTEX, 1u);
    publication.new_queue = false;
    fixture_init(&fixture, &ntasi_agx_ver_g14_13_2, publication.pipe,
                 publication.priority);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 0x80u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 7u);
    for (size_t i = 0; i < sizeof(before); i++)
        before[i] = (uint8_t)(i ^ 0x6du);
    memcpy(fixture.ring + offset, before, sizeof(before));

    check(ntasi_agx_channel_publish_prepare(
              &ntasi_agx_ver_g14_13_2, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_OK &&
              transaction.channel == NTASI_AGX_CHAN_TA1 &&
              transaction.message_size == 0x40u,
          "prepare exact wide G14 channel message");
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14_13_2, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_OK,
          "write wide message");
    check(load_u64le(fixture.ring + offset + 0x04u) ==
              publication.cmdqueue_dva &&
              load_u32le(fixture.ring + offset + 0x0cu) == publication.head &&
              load_u32le(fixture.ring + offset + 0x14u) == 0u,
          "wide message uses exact existing packer layout");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 0x81u);
    check(ntasi_agx_channel_publish_rollback(
              &ntasi_agx_ver_g14_13_2, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_OK &&
              memcmp(fixture.ring + offset, before, sizeof(before)) == 0 &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 7u,
          "written rollback accepts firmware consumer progress");
    check(ntasi_agx_channel_publish_abort(&transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_OK,
          "abort prepared transaction after rollback");
    fixture_free(&fixture);
}

static void test_full_and_invalid_prepare_are_atomic(void)
{
    struct ntasi_agx_channel_publish_transaction transaction;
    struct ntasi_agx_channel_publish_transaction before;
    struct ntasi_agx_run_cmdqueue_publication publication;
    struct fixture fixture;

    publication_init(&publication, NTASI_AGX_PIPE_VERTEX, 0u);
    fixture_init(&fixture, &ntasi_agx_ver_g14x, publication.pipe,
                 publication.priority);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 6u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 5u);
    memset(&transaction, 0x3c, sizeof(transaction));
    before = transaction;
    check(ntasi_agx_channel_publish_prepare(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_ERR_FULL &&
              memcmp(&transaction, &before, sizeof(transaction)) == 0,
          "full ring rejects prepare without output mutation");

    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 0x100u);
    check(ntasi_agx_channel_publish_prepare(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE &&
              memcmp(&transaction, &before, sizeof(transaction)) == 0,
          "out-of-range firmware pointer rejects atomically");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 0x80u);

    fixture.live.channel = NTASI_AGX_CHAN_3D0;
    check(ntasi_agx_channel_publish_prepare(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT &&
              memcmp(&transaction, &before, sizeof(transaction)) == 0,
          "wrong pipe-channel backing rejects atomically");
    fixture.live.channel = NTASI_AGX_CHAN_TA0;
    publication.event_number = 128u;
    check(ntasi_agx_channel_publish_prepare(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT &&
              memcmp(&transaction, &before, sizeof(transaction)) == 0,
          "out-of-range event slot rejects atomically");
    publication.event_number = 127u;
    publication.head = 0x500u;
    check(ntasi_agx_channel_publish_prepare(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT &&
              memcmp(&transaction, &before, sizeof(transaction)) == 0,
          "out-of-range persistent queue head rejects atomically");
    fixture_free(&fixture);
}

static void test_stale_images_and_backing_are_atomic(void)
{
    struct ntasi_agx_channel_publish_transaction transaction;
    struct ntasi_agx_run_cmdqueue_publication publication;
    struct fixture fixture;
    size_t offset = 9u * 0x30u;
    uint8_t foreign;

    publication_init(&publication, NTASI_AGX_PIPE_FRAGMENT, 2u);
    fixture_init(&fixture, &ntasi_agx_ver_g14x, publication.pipe,
                 publication.priority);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 100u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 9u);
    check(ntasi_agx_channel_publish_prepare(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_OK,
          "prepare stale-image test");

    foreign = (uint8_t)(fixture.ring[offset] ^ 1u);
    fixture.ring[offset] = foreign;
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE &&
              fixture.ring[offset] == foreign &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 9u,
          "foreign before-image prevents all writes");
    fixture.ring[offset] ^= 1u;

    fixture.live.ring.dva += UINT64_C(0x10000);
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 9u,
          "replacement ring identity prevents write");
    fixture.live.ring.dva -= UINT64_C(0x10000);
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14_13_2, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE,
          "changed firmware ABI identity prevents write");
    transaction.entry_offset++;
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 9u,
          "corrupt transaction offset rejects before indexing backing");
    transaction.entry_offset--;
    transaction.after_message[0] ^= 1u;
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE,
          "corrupt packed transaction image prevents write");
    transaction.after_message[0] ^= 1u;
    fixture.live.ring.size++;
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE,
          "changed bounded backing extent prevents write");
    fixture.live.ring.size--;
    publication.queue_generation++;
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE,
          "changed logical queue identity prevents write");
    publication.queue_generation--;

    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_OK,
          "write after restoring exact image");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 101u);
    check(ntasi_agx_channel_publish_advance(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 10u,
          "firmware consumer progress permits pointer publication");
    fixture.ring[offset] ^= 1u;
    foreign = fixture.ring[offset];
    check(ntasi_agx_channel_publish_rollback(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE &&
              fixture.ring[offset] == foreign &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 10u,
          "foreign after-image prevents partial rollback");
    fixture.ring[offset] ^= 1u;
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 11u);
    check(ntasi_agx_channel_publish_rollback(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 11u,
          "foreign published pointer prevents rollback");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 10u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 10u);
    check(ntasi_agx_channel_publish_rollback(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR) == 10u,
          "firmware crossing the prior producer prevents rollback");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 101u);
    check(ntasi_agx_channel_publish_rollback(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_OK,
          "rollback accepts bounded firmware consumer progress");
    fixture_free(&fixture);
}

static void test_state_machine_guards(void)
{
    struct ntasi_agx_channel_publish_transaction transaction;
    struct ntasi_agx_run_cmdqueue_publication publication;
    struct fixture fixture;

    publication_init(&publication, NTASI_AGX_PIPE_VERTEX, 0u);
    fixture_init(&fixture, &ntasi_agx_ver_g14x, publication.pipe,
                 publication.priority);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 100u);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 1u);
    memset(&transaction, 0, sizeof(transaction));
    check(ntasi_agx_channel_publish_write(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) ==
              NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE &&
              ntasi_agx_channel_publish_advance(
                  &ntasi_agx_ver_g14x, &publication, &fixture.live,
                  &transaction) ==
                  NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE &&
              ntasi_agx_channel_publish_rollback(
                  &ntasi_agx_ver_g14x, &publication, &fixture.live,
                  &transaction) ==
                  NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE &&
              ntasi_agx_channel_publish_commit(&transaction) ==
                  NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE &&
              ntasi_agx_channel_publish_abort(&transaction) ==
                  NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE,
          "empty transaction rejects every terminal or mutating stage");
    check(ntasi_agx_channel_publish_prepare(
              &ntasi_agx_ver_g14x, &publication, &fixture.live,
              &transaction) == NTASI_AGX_CHANNEL_PUBLISH_OK &&
              ntasi_agx_channel_publish_commit(&transaction) ==
                  NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE &&
              ntasi_agx_channel_publish_abort(&transaction) ==
                  NTASI_AGX_CHANNEL_PUBLISH_OK,
          "prepared transaction permits abort but not commit");
    fixture_free(&fixture);
}

int main(void)
{
    test_g14x_wrap_write_advance_rollback();
    test_g14_wide_message_and_written_rollback();
    test_full_and_invalid_prepare_are_atomic();
    test_stale_images_and_backing_are_atomic();
    test_state_machine_guards();
    printf("agx-channel-publish: reversible pipe-channel publication passed\n");
    return 0;
}
