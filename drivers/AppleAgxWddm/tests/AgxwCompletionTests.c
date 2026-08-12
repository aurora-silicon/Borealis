/* SPDX-License-Identifier: MIT */

#include "agxw_completion.h"
#include "agxw_scheduler_notification.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fixture {
    struct ntasi_agx_queue_store queues;
    struct agxw_completion_store completions;
    struct ntasi_agx_event_channel_live live;
    uint8_t *ring;
    uint8_t *state;
    uint8_t *stamps;
};

static unsigned int checks;

static void check(int condition, const char *message)
{
    checks++;
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static void store_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static uint32_t load_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void fixture_init(struct fixture *fixture)
{
    size_t ring_size = (size_t)NTASI_AGX_EVENT_DRAIN_RING_COUNT *
                       NTASI_AGX_EVENT_MSG_SIZE;

    memset(fixture, 0, sizeof(*fixture));
    fixture->ring = (uint8_t *)calloc(1, ring_size);
    fixture->state = (uint8_t *)calloc(1, NTASI_AGX_CHANSTATE_SIZE);
    fixture->stamps = (uint8_t *)calloc(1, NTASI_AGX_EVENT_ARRAY_SIZE);
    check(fixture->ring != NULL && fixture->state != NULL &&
              fixture->stamps != NULL,
          "allocate completion fixture");
    ntasi_agx_queue_store_init(&fixture->queues);
    agxw_completion_store_init(&fixture->completions);
    fixture->live.channel = NTASI_AGX_CHAN_EVENT;
    fixture->live.ring.data = fixture->ring;
    fixture->live.ring.size = ring_size;
    fixture->live.ring.dva = UINT64_C(0xffffffa500000000);
    fixture->live.state.data = fixture->state;
    fixture->live.state.size = NTASI_AGX_CHANSTATE_SIZE;
    fixture->live.state.dva = UINT64_C(0xffffffa600000000);
    fixture->live.firmware_stamps.data = fixture->stamps;
    fixture->live.firmware_stamps.size = NTASI_AGX_EVENT_ARRAY_SIZE;
    fixture->live.firmware_stamps.dva = UINT64_C(0xffffffa700000000);
}

static void fixture_fini(struct fixture *fixture)
{
    free(fixture->stamps);
    free(fixture->state);
    free(fixture->ring);
    memset(fixture, 0, sizeof(*fixture));
}

static struct ntasi_agx_queue_reservation submit(
    struct fixture *fixture, uint32_t queue_id, uint32_t fence_id,
    uint32_t *owner_slot, bool publish)
{
    struct ntasi_agx_queue_reservation reservation;
    const uint32_t counts[NTASI_AGX_QUEUE_PIPE_COUNT] = {0u, 1u, 0u};
    uint32_t generation;

    memset(&reservation, 0, sizeof(reservation));
    check(ntasi_agx_queue_create(
              &fixture->queues, queue_id, 32u, &generation) ==
              NTASI_AGX_QUEUE_OK,
          "create logical queue");
    check(ntasi_agx_queue_prepare(
              &fixture->queues, queue_id, counts, counts, NULL, 0u,
              &reservation) == NTASI_AGX_QUEUE_OK,
          "reserve queue submission");
    check(agxw_completion_owner_register(
              &fixture->completions, &reservation, fence_id, owner_slot) ==
              AGXW_COMPLETION_OK,
          "retain WDDM scheduler fence owner");
    check(agxw_completion_owner_arm(
              &fixture->completions, *owner_slot, &reservation) ==
              AGXW_COMPLETION_OK &&
              ntasi_agx_queue_arm(
                  &fixture->queues, reservation.token) ==
                  NTASI_AGX_QUEUE_OK,
          "arm completion and queue ledgers");
    if (publish) {
        check(ntasi_agx_queue_publish(
                  &fixture->queues, reservation.token) ==
                  NTASI_AGX_QUEUE_OK &&
                  agxw_completion_owner_publish(
                      &fixture->completions, *owner_slot,
                      reservation.token) == AGXW_COMPLETION_OK,
              "publish queue and scheduler ownership");
    }
    return reservation;
}

static void post_flag(struct fixture *fixture, uint32_t entry_index,
                      uint8_t slot, uint32_t stamp)
{
    uint8_t *message = fixture->ring +
                       (size_t)entry_index * NTASI_AGX_EVENT_MSG_SIZE;

    memset(message, 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(message, NTASI_AGX_EVENT_FLAG);
    store_u32le(message + 4u + (size_t)(slot / 32u) * 4u,
                UINT32_C(1) << (slot % 32u));
    store_u32le(fixture->stamps + (size_t)slot *
                                    NTASI_AGX_EVENT_STAMP_SIZE,
                stamp);
    store_u32le(fixture->state + NTASI_AGX_CHANSTATE_RPTR, entry_index);
    store_u32le(fixture->state + NTASI_AGX_CHANSTATE_WPTR,
                (entry_index + 1u) % NTASI_AGX_EVENT_DRAIN_RING_COUNT);
}

static void test_success_retry_and_exact_retirement(void)
{
    struct agxw_completion_transaction transaction;
    struct agxw_completion_notification notification;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;

    fixture_init(&fixture);
    reservation = submit(&fixture, 7u, UINT32_C(0xfedcba98),
                         &owner_slot, true);
    post_flag(&fixture, 0u, reservation.event_slot[1],
              reservation.target_stamp[1]);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK,
          "prepare Event completion without consuming rptr");
    check(load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 0u,
          "prepare retains application/Event message ownership");
    check(agxw_completion_event_apply(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 1u,
          "apply retires queue before committing Event rptr");

    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              notification.token == reservation.token &&
              notification.owner_slot == owner_slot &&
              notification.submission_fence_id == UINT32_C(0xfedcba98) &&
              notification.succeeded &&
              notification.fault == NTASI_AGX_QUEUE_FAULT_NONE,
          "begin exact WDDM DMA-completed notification");
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
              AGXW_COMPLETION_ERR_OWNER,
          "in-flight scheduler callback cannot duplicate notification");
    check(agxw_completion_notification_cancel(
              &fixture.completions, &notification) == AGXW_COMPLETION_OK,
          "failed synchronize callback retains outcome for retry");
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              agxw_completion_notification_commit(
                  &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK,
          "successful scheduler callback consumes outcome exactly once");
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_EMPTY &&
              fixture.completions.owners.records[owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_FREE &&
              fixture.completions.fences[owner_slot].token == 0u,
          "terminal owner and fence ledger release together");
    fixture_fini(&fixture);
}

static void test_unpublished_event_is_retained(void)
{
    struct agxw_completion_transaction transaction;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;

    fixture_init(&fixture);
    reservation = submit(&fixture, 8u, 0u, &owner_slot, false);
    check(ntasi_agx_queue_publish(&fixture.queues, reservation.token) ==
              NTASI_AGX_QUEUE_OK,
          "publish queue before scheduler owner for negative test");
    post_flag(&fixture, 0u, reservation.event_slot[1],
              reservation.target_stamp[1]);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_ERR_OWNER &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 0u &&
              transaction.state == AGXW_COMPLETION_TRANSACTION_EMPTY,
          "completion before durable scheduler owner cannot consume Event");
    check(agxw_completion_owner_publish(
              &fixture.completions, owner_slot, reservation.token) ==
              AGXW_COMPLETION_OK &&
              agxw_completion_event_prepare(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK &&
              agxw_completion_event_apply(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK,
          "same retained Event completes after scheduler owner publication");
    fixture_fini(&fixture);
}

static void test_host_failure_uses_same_fence_route(void)
{
    struct agxw_completion_notification notification;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;

    fixture_init(&fixture);
    reservation = submit(&fixture, 9u, 77u, &owner_slot, true);
    ntasi_agx_queue_fail_all(
        &fixture.queues, NTASI_AGX_QUEUE_FAULT_TRANSPORT);
    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              notification.token == reservation.token &&
              notification.submission_fence_id == 77u &&
              !notification.succeeded &&
              notification.fault == NTASI_AGX_QUEUE_FAULT_TRANSPORT,
          "host fail-all terminalizes exact published WDDM owner");
    check(agxw_completion_notification_commit(
              &fixture.queues, &fixture.completions, &notification) ==
              AGXW_COMPLETION_OK,
          "legal scheduler fault notification retires failed outcome");
    fixture_fini(&fixture);
}

static void test_reversible_owner_and_poison_boundary(void)
{
    struct agxw_completion_transaction transaction;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;

    fixture_init(&fixture);
    reservation = submit(&fixture, 10u, 5u, &owner_slot, false);
    check(agxw_completion_owner_unarm(
              &fixture.completions, owner_slot, reservation.token) ==
                  AGXW_COMPLETION_OK &&
              ntasi_agx_queue_unarm_retained(
                  &fixture.queues, reservation.token) ==
                  NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_abort(
                  &fixture.queues, reservation.token) ==
                  NTASI_AGX_QUEUE_OK &&
              agxw_completion_owner_abort(
                  &fixture.completions, owner_slot, reservation.token) ==
                  AGXW_COMPLETION_OK,
          "pre-visible arm can unwind without scheduler notification");
    fixture_fini(&fixture);

    fixture_init(&fixture);
    reservation = submit(&fixture, 11u, 6u, &owner_slot, true);
    post_flag(&fixture, 0u, reservation.event_slot[1],
              reservation.target_stamp[1]);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK,
          "prepare poison-boundary Event");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 2u);
    check(agxw_completion_event_apply(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_ERR_POISONED &&
              transaction.state == AGXW_COMPLETION_TRANSACTION_POISONED,
          "post-outcome rptr invariant breach poisons instead of replaying");
    check(agxw_completion_event_apply(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_ERR_POISONED &&
              agxw_completion_event_abort(&transaction) ==
                  AGXW_COMPLETION_ERR_POISONED,
          "poisoned Event transaction permits neither replay nor rollback");
    fixture_fini(&fixture);
}

static void test_reset_retains_only_paging_scheduler_terminals(void)
{
    uint64_t ring[8] = {0u};
    uint32_t head;
    uint32_t tail;
    uint32_t count;

    ring[6] = agxw_scheduler_notification_pack(4u, false, true);
    ring[7] = agxw_scheduler_notification_pack(5u, false, false);
    ring[0] = agxw_scheduler_notification_pack(7u, false, true);
    ring[1] = agxw_scheduler_notification_pack(8u, true, false);
    ring[2] = agxw_scheduler_notification_pack(9u, true, true);
    check(agxw_scheduler_notification_retain_paging(
              ring, 8u, 6u, 5u, &head, &tail, &count),
          "compact wrapped reset scheduler ring");
    check(head == 6u && tail == 1u && count == 3u,
          "reset retains exact wrapped paging population");
    check((uint32_t)ring[6] == 4u &&
              agxw_scheduler_notification_is_paging(ring[6]) &&
              (uint32_t)ring[7] == 7u &&
              agxw_scheduler_notification_is_paging(ring[7]) &&
              (uint32_t)ring[0] == 9u &&
              agxw_scheduler_notification_is_paging(ring[0]),
          "reset preserves paging FIFO order and fault terminal");
    check(ring[1] == 0u && ring[2] == 0u,
          "reset discards stale nonpaging terminals");

    ring[3] = agxw_scheduler_notification_pack(10u, false, false);
    ring[4] = agxw_scheduler_notification_pack(11u, true, false);
    check(agxw_scheduler_notification_retain_paging(
              ring, 8u, 3u, 2u, &head, &tail, &count) &&
              head == 0u && tail == 0u && count == 0u &&
              ring[3] == 0u && ring[4] == 0u,
          "all-nonpaging reset epoch becomes an empty canonical ring");
}

int main(void)
{
    test_success_retry_and_exact_retirement();
    test_unpublished_event_is_retained();
    test_host_failure_uses_same_fence_route();
    test_reversible_owner_and_poison_boundary();
    test_reset_retains_only_paging_scheduler_terminals();
    printf("AgxwCompletionTests: PASS (%u checks)\n", checks);
    return 0;
}
