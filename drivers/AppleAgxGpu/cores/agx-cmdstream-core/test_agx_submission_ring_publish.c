/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_submission_ring_publish.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct live_fixture {
    struct ntasi_agx_submission_ring_live live;
    uint8_t *ring[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint8_t *state[NTASI_AGX_QUEUE_PIPE_COUNT];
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
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t load_u64(const uint8_t *p)
{
    uint64_t value = 0;
    uint32_t i;

    for (i = 0; i < 8; i++)
        value |= (uint64_t)p[i] << (8u * i);
    return value;
}

static void store_u32(uint8_t *p, uint32_t value)
{
    uint32_t i;

    for (i = 0; i < 4; i++)
        p[i] = (uint8_t)(value >> (8u * i));
}

static void store_u64(uint8_t *p, uint64_t value)
{
    uint32_t i;

    for (i = 0; i < 8; i++)
        p[i] = (uint8_t)(value >> (8u * i));
}

static void fixture_init(struct live_fixture *fixture)
{
    uint32_t pipe;

    memset(fixture, 0, sizeof(*fixture));
    fixture->live.queue_id = 7;
    fixture->live.queue_generation = 3;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        fixture->ring[pipe] = calloc(1, NTASI_AGX_G14X_RING_BYTES);
        fixture->state[pipe] = calloc(
            1, NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE);
        check(fixture->ring[pipe] != NULL && fixture->state[pipe] != NULL,
              "allocate live ring fixture");
        fixture->live.ring[pipe].data = fixture->ring[pipe];
        fixture->live.ring[pipe].size = NTASI_AGX_G14X_RING_BYTES;
        fixture->live.ring[pipe].dva =
            UINT64_C(0xffffffa100000000) +
            (uint64_t)pipe * UINT64_C(0x10000);
        fixture->live.ring_state[pipe].data = fixture->state[pipe];
        fixture->live.ring_state[pipe].size =
            NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE;
        fixture->live.ring_state[pipe].dva =
            UINT64_C(0xffffffa200000000) +
            (uint64_t)pipe * UINT64_C(0x10000);
    }
}

static void fixture_free(struct live_fixture *fixture)
{
    uint32_t pipe;

    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        free(fixture->state[pipe]);
        free(fixture->ring[pipe]);
    }
    memset(fixture, 0, sizeof(*fixture));
}

static void shadow_init(struct ntasi_agx_submission_shadow_ring *shadow)
{
    memset(shadow, 0, sizeof(*shadow));
    shadow->token = UINT64_C(0x1122334455667788);
    shadow->queue_id = 7;
    shadow->queue_generation = 3;
    shadow->pipe_mask = NTASI_AGX_QUEUE_PIPE_VERTEX_BIT |
                        NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT;
    shadow->count[0] = 2;
    shadow->end_wptr[0] = 1;
    shadow->entries[0][0].ring_index =
        NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u;
    shadow->entries[0][0].work_dva = UINT64_C(0xffffffa000008000);
    shadow->entries[0][1].ring_index = 0;
    shadow->entries[0][1].work_dva = UINT64_C(0xffffffa000010000);
    shadow->count[2] = 1;
    shadow->end_wptr[2] = 20;
    shadow->entries[2][0].ring_index = 19;
    shadow->entries[2][0].work_dva = UINT64_C(0xffffffa000018000);
}

static void seed_live(struct live_fixture *fixture)
{
    store_u32(fixture->state[0] + NTASI_AGX_G14X_RING_CPU_WPTR,
              NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u);
    store_u32(fixture->state[2] + NTASI_AGX_G14X_RING_CPU_WPTR, 19);
    store_u64(fixture->ring[0] +
                  (size_t)(NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u) * 8u,
              UINT64_C(0x1111111111111110));
    store_u64(fixture->ring[0], UINT64_C(0x2222222222222220));
    store_u64(fixture->ring[2] + 19u * 8u,
              UINT64_C(0x3333333333333330));
}

static void test_apply_rollback_commit(void)
{
    struct ntasi_agx_submission_shadow_ring *shadow = malloc(sizeof(*shadow));
    struct ntasi_agx_submission_ring_publish_transaction *tx =
        malloc(sizeof(*tx));
    struct live_fixture fixture;

    check(shadow != NULL && tx != NULL, "allocate transaction fixture");
    fixture_init(&fixture);
    shadow_init(shadow);
    seed_live(&fixture);
    memset(tx, 0xa5, sizeof(*tx));
    check(ntasi_agx_submission_ring_publish_prepare(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK,
          "prepare wrapped transaction");
    check(load_u64(fixture.ring[0]) == UINT64_C(0x2222222222222220) &&
              load_u32(fixture.state[0] + NTASI_AGX_G14X_RING_CPU_WPTR) ==
                  NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u,
          "prepare is mutation-free");
    check(ntasi_agx_submission_ring_publish_apply_entries(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK,
          "apply wrapped ring entries");
    check(load_u64(fixture.ring[0] +
                       (size_t)(NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u) * 8u) ==
                  shadow->entries[0][0].work_dva &&
              load_u64(fixture.ring[0]) == shadow->entries[0][1].work_dva &&
              load_u64(fixture.ring[2] + 19u * 8u) ==
                  shadow->entries[2][0].work_dva &&
              load_u32(fixture.state[0] + NTASI_AGX_G14X_RING_CPU_WPTR) ==
                  NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u &&
              load_u32(fixture.state[2] + NTASI_AGX_G14X_RING_CPU_WPTR) == 19,
          "entry apply leaves write pointers unpublished");
    check(ntasi_agx_submission_ring_publish_wptr(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK &&
              load_u32(fixture.state[0] + NTASI_AGX_G14X_RING_CPU_WPTR) == 1 &&
              load_u32(fixture.state[2] + NTASI_AGX_G14X_RING_CPU_WPTR) == 20,
          "publish exact write pointers after entries");
    check(ntasi_agx_submission_ring_rollback_wptr(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK,
          "rollback published pointers");
    check(load_u64(fixture.ring[0]) == shadow->entries[0][1].work_dva &&
              load_u32(fixture.state[0] + NTASI_AGX_G14X_RING_CPU_WPTR) ==
                  NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u,
          "pointer rollback retains applied entries");
    check(ntasi_agx_submission_ring_rollback_entries(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK,
          "rollback applied entries");
    check(load_u64(fixture.ring[0] +
                       (size_t)(NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u) * 8u) ==
                  UINT64_C(0x1111111111111110) &&
              load_u64(fixture.ring[0]) == UINT64_C(0x2222222222222220) &&
              load_u64(fixture.ring[2] + 19u * 8u) ==
                  UINT64_C(0x3333333333333330) &&
              load_u32(fixture.state[0] + NTASI_AGX_G14X_RING_CPU_WPTR) ==
                  NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u &&
              load_u32(fixture.state[2] + NTASI_AGX_G14X_RING_CPU_WPTR) == 19,
          "rollback restores exact prior bytes");
    check(ntasi_agx_submission_ring_publish_apply_entries(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK &&
              ntasi_agx_submission_ring_publish_wptr(
                  shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK &&
              ntasi_agx_submission_ring_publish_commit(tx) ==
                  NTASI_AGX_RING_PUBLISH_OK,
          "reapply and commit");
    {
        const uint8_t zero[sizeof(*tx)] = {0};

        check(memcmp(tx, zero, sizeof(*tx)) == 0,
              "commit clears transaction owner");
    }
    fixture_free(&fixture);
    free(tx);
    free(shadow);
}

static void test_failures_are_atomic(void)
{
    struct ntasi_agx_submission_shadow_ring *shadow = malloc(sizeof(*shadow));
    struct ntasi_agx_submission_ring_publish_transaction *tx =
        malloc(sizeof(*tx));
    struct ntasi_agx_submission_ring_publish_transaction *before =
        malloc(sizeof(*before));
    struct live_fixture fixture;
    uint64_t old;

    check(shadow != NULL && tx != NULL && before != NULL,
          "allocate failure fixtures");
    fixture_init(&fixture);
    shadow_init(shadow);
    seed_live(&fixture);

    memset(tx, 0x5a, sizeof(*tx));
    memcpy(before, tx, sizeof(*tx));
    fixture.live.queue_id++;
    check(ntasi_agx_submission_ring_publish_prepare(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_STALE &&
              memcmp(tx, before, sizeof(*tx)) == 0,
          "wrong queue backing rejects prepare atomically");
    fixture.live.queue_id--;
    store_u32(fixture.state[0] + NTASI_AGX_G14X_RING_CPU_WPTR, 17);
    check(ntasi_agx_submission_ring_publish_prepare(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_STALE &&
              memcmp(tx, before, sizeof(*tx)) == 0,
          "stale prepare leaves transaction unchanged");
    store_u32(fixture.state[0] + NTASI_AGX_G14X_RING_CPU_WPTR,
              NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u);
    store_u32(fixture.state[2] + NTASI_AGX_G14X_RING_CPU_WPTR, 18);
    check(ntasi_agx_submission_ring_publish_prepare(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_STALE &&
              memcmp(tx, before, sizeof(*tx)) == 0,
          "later-pipe stale prepare is mutation-free");
    store_u32(fixture.state[2] + NTASI_AGX_G14X_RING_CPU_WPTR, 19);
    check(ntasi_agx_submission_ring_publish_prepare(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK,
          "prepare failure test transaction");

    old = load_u64(fixture.ring[0]);
    fixture.ring[0][0] ^= 1u;
    check(ntasi_agx_submission_ring_publish_apply_entries(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_STALE &&
              load_u32(fixture.state[0] + NTASI_AGX_G14X_RING_CPU_WPTR) ==
                  NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u,
          "stale entry rejects apply without pointer mutation");
    store_u64(fixture.ring[0], old);

    tx->count[0] = NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES + 1u;
    check(ntasi_agx_submission_ring_publish_apply_entries(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_STALE &&
              load_u64(fixture.ring[0]) == old,
          "corrupt transaction geometry rejects before indexing");
    tx->count[0] = shadow->count[0];
    fixture.live.ring[0].dva += UINT64_C(0x10000);
    check(ntasi_agx_submission_ring_publish_apply_entries(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_STALE &&
              load_u64(fixture.ring[0]) == old,
          "replacement backing identity rejects apply");
    fixture.live.ring[0].dva -= UINT64_C(0x10000);
    fixture.live.queue_generation++;
    check(ntasi_agx_submission_ring_publish_apply_entries(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_STALE &&
              load_u64(fixture.ring[0]) == old,
          "wrong queue generation rejects apply");
    fixture.live.queue_generation--;
    shadow->entries[0][1].work_dva += 8u;
    check(ntasi_agx_submission_ring_publish_apply_entries(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_STALE &&
              load_u64(fixture.ring[0]) == old,
          "changed shadow identity rejects apply");
    shadow->entries[0][1].work_dva -= 8u;
    check(ntasi_agx_submission_ring_publish_abort(tx) ==
              NTASI_AGX_RING_PUBLISH_OK &&
              ntasi_agx_submission_ring_publish_commit(tx) ==
              NTASI_AGX_RING_PUBLISH_ERR_STATE,
          "abort is prepared-only and clears ownership");

    shadow->reserved[2] = 1;
    memset(tx, 0x3c, sizeof(*tx));
    memcpy(before, tx, sizeof(*tx));
    check(ntasi_agx_submission_ring_publish_prepare(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_SHADOW &&
              memcmp(tx, before, sizeof(*tx)) == 0,
          "noncanonical shadow reserved bytes are rejected");
    shadow->reserved[2] = 0;
    shadow->entries[1][0].work_dva = UINT64_C(0x8000);
    check(ntasi_agx_submission_ring_publish_prepare(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_SHADOW &&
              memcmp(tx, before, sizeof(*tx)) == 0,
          "inactive-pipe payload is rejected");
    shadow->entries[1][0].work_dva = 0;

    fixture.live.ring[1].size = NTASI_AGX_G14X_RING_BYTES - 1u;
    check(ntasi_agx_submission_ring_publish_prepare(
              shadow, &fixture.live, tx) ==
                  NTASI_AGX_RING_PUBLISH_ERR_ARGUMENT &&
              memcmp(tx, before, sizeof(*tx)) == 0,
          "short persistent buffer is rejected atomically");

    fixture_free(&fixture);
    free(before);
    free(tx);
    free(shadow);
}

static void test_rollback_revalidates_after_image(void)
{
    struct ntasi_agx_submission_shadow_ring *shadow = malloc(sizeof(*shadow));
    struct ntasi_agx_submission_ring_publish_transaction *tx =
        malloc(sizeof(*tx));
    struct live_fixture fixture;
    uint64_t foreign = UINT64_C(0xabcdef0123456780);

    check(shadow != NULL && tx != NULL, "allocate rollback fixtures");
    fixture_init(&fixture);
    shadow_init(shadow);
    seed_live(&fixture);
    check(ntasi_agx_submission_ring_publish_prepare(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK &&
              ntasi_agx_submission_ring_publish_apply_entries(
                  shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK &&
              ntasi_agx_submission_ring_publish_wptr(
                  shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_OK,
          "apply rollback revalidation transaction");
    store_u64(fixture.ring[2] + 19u * 8u, foreign);
    check(ntasi_agx_submission_ring_rollback_wptr(
              shadow, &fixture.live, tx) == NTASI_AGX_RING_PUBLISH_ERR_STALE &&
              load_u64(fixture.ring[2] + 19u * 8u) == foreign &&
              load_u32(fixture.state[0] + NTASI_AGX_G14X_RING_CPU_WPTR) == 1,
          "foreign after-image prevents partial rollback");

    fixture_free(&fixture);
    free(tx);
    free(shadow);
}

int main(void)
{
    test_apply_rollback_commit();
    test_failures_are_atomic();
    test_rollback_revalidates_after_image();
    printf("agx-submission-ring-publish: reversible wrapped writes passed\n");
    return 0;
}
