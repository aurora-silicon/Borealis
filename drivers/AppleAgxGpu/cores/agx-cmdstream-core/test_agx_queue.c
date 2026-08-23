/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_queue.h"
#include "agx_cmdstream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-queue: FAIL: %s\n", what);
        exit(1);
    }
}

static struct ntasi_agx_queue_sync timeline_sync(uint32_t handle, uint64_t point)
{
    struct ntasi_agx_queue_sync sync = {
        .kind = NTASI_AGX_QUEUE_SYNC_TIMELINE,
        .handle = handle,
        .point = point,
    };
    return sync;
}

static struct ntasi_agx_queue_sync binary_sync(uint32_t handle)
{
    struct ntasi_agx_queue_sync sync = {
        .kind = NTASI_AGX_QUEUE_SYNC_BINARY,
        .handle = handle,
        .point = 0,
    };
    return sync;
}

static void create_queue(struct ntasi_agx_queue_store *store, uint32_t queue_id,
                         uint32_t ring_count, uint32_t *generation)
{
    check(ntasi_agx_queue_create(store, queue_id, ring_count, generation) ==
              NTASI_AGX_QUEUE_OK,
          "queue create");
}

static void test_abort_before_arm(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation reservation;
    uint32_t commands[3] = {1, 0, 0};
    uint32_t generation;
    uint8_t slot;
    struct ntasi_agx_queue_sync output = timeline_sync(17, 23);
    struct ntasi_agx_queue_sync wrong = timeline_sync(17, 24);

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 1, 0x100, &generation);
    check(ntasi_agx_queue_can_destroy(&store, 1) == NTASI_AGX_QUEUE_OK,
          "idle queue is destroyable");
    check(generation == 1, "first queue generation");
    check(ntasi_agx_queue_prepare(&store, 1, commands, commands, &output, 1, &reservation) ==
              NTASI_AGX_QUEUE_OK,
          "prepare abortable reservation");
    check(ntasi_agx_queue_can_destroy(&store, 1) ==
              NTASI_AGX_QUEUE_ERR_BUSY,
          "prepared owner blocks destroy preflight");
    check(ntasi_agx_queue_validate_prepared_outputs(
              &store, reservation.token, &output, 1) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_validate_prepared_outputs(
                  &store, reservation.token, &wrong, 1) ==
                  NTASI_AGX_QUEUE_ERR_ARGUMENT &&
              ntasi_agx_queue_validate_prepared_outputs(
                  &store, reservation.token, NULL, 0) ==
                  NTASI_AGX_QUEUE_ERR_ARGUMENT,
          "prepared output identity is exact and mutation-free");
    slot = reservation.event_slot[0];
    check(slot < NTASI_AGX_QUEUE_EVENT_SLOTS, "prepare acquired event slot");
    check(reservation.new_pipe_mask == NTASI_AGX_QUEUE_PIPE_VERTEX_BIT,
          "first reservation marks pipe new");
    check(reservation.start_wptr[0] == 0 && reservation.end_wptr[0] == 1,
          "reservation pins ring span");
    check(reservation.start_stamp[0] == ntasi_agx_stamp_init(slot) &&
              reservation.start_event_seq[0] == 0,
          "reservation exposes exact pre-submit stamp and event sequence");
    check(ntasi_agx_queue_abort(&store, reservation.token) == NTASI_AGX_QUEUE_OK,
          "unarmed reservation aborts");
    check(!store.slots[slot].in_use, "abort releases idle event slot");
    check(ntasi_agx_queue_arm(&store, reservation.token) == NTASI_AGX_QUEUE_ERR_NOT_FOUND,
          "aborted token cannot be armed");
    check(ntasi_agx_queue_destroy(&store, 1) == NTASI_AGX_QUEUE_OK,
          "empty queue destroys");
    create_queue(&store, 1, 0x100, &generation);
    check(generation == 2, "queue recreation increments generation");
}

static void test_retained_arm_unarm_and_prior_query(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation reservation;
    uint32_t commands[3] = {0, 1, 1};
    bool prior[2] = {true, true};
    uint32_t generation;

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 2, 8, &generation);
    check(ntasi_agx_queue_query_prior_events(&store, 2, prior) ==
              NTASI_AGX_QUEUE_OK && !prior[0] && !prior[1],
          "new queue reports no prior fragment/compute events");
    check(ntasi_agx_queue_prepare(
              &store, 2, commands, commands, NULL, 0, &reservation) ==
              NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_arm(&store, reservation.token) ==
              NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_unarm_retained(
                  &store, reservation.token) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_abort(&store, reservation.token) ==
              NTASI_AGX_QUEUE_OK,
          "retained-output arm reverses before publication");
    check(ntasi_agx_queue_query_prior_events(&store, 2, prior) ==
              NTASI_AGX_QUEUE_OK && !prior[0] && !prior[1],
          "aborted retained arm releases newly allocated prior slots");
    check(ntasi_agx_queue_unarm_retained(&store, reservation.token) ==
              NTASI_AGX_QUEUE_ERR_NOT_FOUND,
          "retained unarm cannot reuse an aborted token");
}

static void test_multpipe_completion_transaction(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_queue_outcome outcome;
    struct ntasi_agx_queue_sync syncs[2] = {timeline_sync(7, 19), binary_sync(9)};
    uint32_t commands[3] = {2, 1, 0};
    uint32_t generation;
    uint8_t vertex_slot;
    uint8_t fragment_slot;

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 3, 8, &generation);
    check(ntasi_agx_queue_prepare(&store, 3, commands, commands, syncs, 2, &reservation) ==
              NTASI_AGX_QUEUE_OK,
          "prepare two-pipe transaction");
    vertex_slot = reservation.event_slot[0];
    fragment_slot = reservation.event_slot[1];
    check(vertex_slot != fragment_slot, "two active pipes own distinct event slots");
    check(reservation.target_stamp[0] == ((uint32_t)vertex_slot << 24) + 0x200,
          "vertex target advances once per command");
    check(reservation.target_stamp[1] == ((uint32_t)fragment_slot << 24) + 0x100,
          "fragment target advances once per command");

    check(ntasi_agx_queue_arm(&store, reservation.token) == NTASI_AGX_QUEUE_OK,
          "materialized transaction arms");
    check(ntasi_agx_queue_abort(&store, reservation.token) == NTASI_AGX_QUEUE_ERR_BAD_STATE,
          "armed transaction cannot silently abort");
    check(ntasi_agx_queue_publish(&store, reservation.token) == NTASI_AGX_QUEUE_OK,
          "armed transaction publishes");
    check(ntasi_agx_queue_publish(&store, reservation.token) == NTASI_AGX_QUEUE_ERR_BAD_STATE,
          "transaction cannot publish twice");

    check(ntasi_agx_queue_complete_slot(&store, vertex_slot,
                                         reservation.target_stamp[0]) == NTASI_AGX_QUEUE_OK,
          "vertex completion accepted");
    check(ntasi_agx_queue_take_outcome(&store, &outcome) == NTASI_AGX_QUEUE_ERR_NOT_FOUND,
          "output fence waits for every used pipe");
    check(ntasi_agx_queue_complete_slot(&store, fragment_slot,
                                         reservation.target_stamp[1]) == NTASI_AGX_QUEUE_OK,
          "fragment completion accepted");
    check(ntasi_agx_queue_take_outcome(&store, &outcome) == NTASI_AGX_QUEUE_OK,
          "fully retired transaction produces outcome");
    check(outcome.succeeded && outcome.fault == NTASI_AGX_QUEUE_FAULT_NONE,
          "retired transaction succeeds");
    check(outcome.token == reservation.token && outcome.queue_id == 3 &&
              outcome.queue_generation == generation,
          "outcome preserves transaction identity");
    check(outcome.out_sync_count == 2 && outcome.out_syncs[0].handle == 7 &&
              outcome.out_syncs[0].point == 19 && outcome.out_syncs[1].handle == 9,
          "outcome preserves exact output sync set");
    check(!store.slots[vertex_slot].in_use && !store.slots[fragment_slot].in_use,
          "outcome cleanup releases idle slots");
    check(ntasi_agx_queue_complete_slot(&store, vertex_slot,
                                         reservation.target_stamp[0]) ==
              NTASI_AGX_QUEUE_ERR_STALE,
          "late completion cannot target released slot");
}

static void test_ring_backpressure_and_reuse(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation full;
    struct ntasi_agx_queue_reservation next;
    struct ntasi_agx_queue_outcome outcome;
    uint32_t three[3] = {0, 0, 3};
    uint32_t one[3] = {0, 0, 1};
    uint32_t generation;

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 1, 4, &generation);
    check(ntasi_agx_queue_prepare(&store, 1, three, one, NULL, 0, &full) ==
              NTASI_AGX_QUEUE_OK,
          "reserve ring_count-1 entries with one stamp event");
    check(full.command_count[2] == 3 && full.event_count[2] == 1 &&
              full.target_stamp[2] ==
                  ntasi_agx_stamp_next(ntasi_agx_stamp_init(full.event_slot[2])),
          "barrier ring entries do not advance completion stamp");
    check(ntasi_agx_queue_arm(&store, full.token) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_publish(&store, full.token) == NTASI_AGX_QUEUE_OK,
          "publish full usable ring");
    check(ntasi_agx_queue_prepare(&store, 1, one, one, NULL, 0, &next) ==
              NTASI_AGX_QUEUE_ERR_BUSY,
          "ring backpressure is fail-closed");
    check(ntasi_agx_queue_complete_slot(&store, full.event_slot[2],
                                         full.target_stamp[2]) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_take_outcome(&store, &outcome) == NTASI_AGX_QUEUE_OK,
          "completion frees ring entries at outcome boundary");
    check(ntasi_agx_queue_prepare(&store, 1, one, one, NULL, 0, &next) ==
              NTASI_AGX_QUEUE_OK,
          "ring accepts work after retirement");
    check(next.start_wptr[2] == 3 && next.end_wptr[2] == 0,
          "ring pointer wraps without ambiguity");
    check(next.start_stamp[2] == full.target_stamp[2] &&
              next.start_event_seq[2] == 1,
          "reused pipe carries committed stamp and event sequence baseline");
    check(ntasi_agx_queue_abort(&store, next.token) == NTASI_AGX_QUEUE_OK,
          "wrapped reservation still aborts safely");
}

static void test_idle_event_reuse_does_not_reregister_workqueue(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_queue_outcome outcome;
    uint32_t compute[3] = {0, 0, 1};
    uint32_t generation;
    uint32_t previous_stamp = 0;
    uint8_t slot = NTASI_AGX_QUEUE_NO_SLOT;

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 7, 4, &generation);

    /* Seven complete idle cycles reproduce the live failure boundary: the
     * seventh compute is published at ring index 2 (done/rptr=2, wptr=3).
     * Only cycle zero may advertise the persistent QueueInfo as new. */
    for (uint32_t submit = 0; submit < 7u; submit++) {
        check(ntasi_agx_queue_prepare(
                  &store, 7, compute, compute, NULL, 0, &reservation) ==
                  NTASI_AGX_QUEUE_OK,
              "prepare repeated compute on persistent WorkQueue");
        if (submit == 0) {
            slot = reservation.event_slot[2];
            check(reservation.new_pipe_mask ==
                      NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT,
                  "first compute registers its WorkQueue exactly once");
        } else {
            check(reservation.event_slot[2] == slot,
                  "same WorkQueue reacquires its tokenized Event slot");
            check(reservation.new_pipe_mask == 0,
                  "Event reacquisition does not re-register QueueInfo");
            check(reservation.start_stamp[2] == previous_stamp,
                  "reacquired Event preserves stamp continuity");
        }
        check(reservation.start_wptr[2] == submit % 4u &&
                  reservation.end_wptr[2] == (submit + 1u) % 4u,
              "persistent WorkQueue advances and wraps exact ring slots");
        previous_stamp = reservation.target_stamp[2];
        check(ntasi_agx_queue_arm(&store, reservation.token) ==
                      NTASI_AGX_QUEUE_OK &&
                  ntasi_agx_queue_publish(&store, reservation.token) ==
                      NTASI_AGX_QUEUE_OK &&
                  ntasi_agx_queue_complete_slot(
                      &store, slot, reservation.target_stamp[2]) ==
                      NTASI_AGX_QUEUE_OK &&
                  ntasi_agx_queue_take_outcome(&store, &outcome) ==
                      NTASI_AGX_QUEUE_OK,
              "complete repeated compute and release idle Event slot");
        check(!store.slots[slot].in_use &&
                  store.queues[6].pipes[2].event_slot ==
                      NTASI_AGX_QUEUE_NO_SLOT,
              "idle Event release does not recreate WorkQueue");
    }
}

static void test_prior_dependency_snapshot(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation render;
    struct ntasi_agx_queue_reservation compute;
    struct ntasi_agx_queue_outcome outcome;
    uint32_t fragment[3] = {0, 1, 0};
    uint32_t compute_only[3] = {0, 0, 1};
    uint32_t generation;

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 4, 8, &generation);
    check(ntasi_agx_queue_prepare(
              &store, 4, fragment, fragment, NULL, 0, &render) ==
              NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_arm(&store, render.token) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_publish(&store, render.token) ==
                  NTASI_AGX_QUEUE_OK,
          "publish render dependency source");
    check(ntasi_agx_queue_prepare(
              &store, 4, compute_only, compute_only, NULL, 0, &compute) ==
              NTASI_AGX_QUEUE_OK,
          "prepare compute while render event is live");
    check(compute.prior_event_valid[0] &&
              compute.prior_event_slot[0] == render.event_slot[1] &&
              compute.prior_event_stamp[0] == render.target_stamp[1] &&
              !compute.prior_event_valid[1],
          "reservation snapshots prior fragment event for barrier index zero");
    check(ntasi_agx_queue_abort(&store, compute.token) == NTASI_AGX_QUEUE_OK,
          "abort dependency consumer before arm");
    check(ntasi_agx_queue_complete_slot(
              &store, render.event_slot[1], render.target_stamp[1]) ==
              NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_take_outcome(&store, &outcome) ==
                  NTASI_AGX_QUEUE_OK,
          "retire dependency source");
}

static void test_stamp_window_backpressure(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation reservation;
    uint32_t too_many[3] = {NTASI_AGX_QUEUE_MAX_BUSY_STAMPS, 0, 0};
    uint32_t maximum[3] = {NTASI_AGX_QUEUE_MAX_BUSY_STAMPS - 1, 0, 0};
    uint32_t generation;

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 1, 0x500, &generation);
    check(ntasi_agx_queue_prepare(&store, 1, too_many, too_many, NULL, 0, &reservation) ==
              NTASI_AGX_QUEUE_ERR_BUSY,
          "127th busy stamp remains reserved as wrap guard");
    check(ntasi_agx_queue_prepare(&store, 1, maximum, maximum, NULL, 0, &reservation) ==
              NTASI_AGX_QUEUE_OK,
          "126 busy stamps fit current Asahi window");
    check(ntasi_agx_queue_abort(&store, reservation.token) == NTASI_AGX_QUEUE_OK,
          "maximum stamp-window reservation aborts");
}

static void test_invalid_stamp_fault_and_recovery(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_queue_outcome outcome;
    uint32_t commands[3] = {0, 1, 0};
    uint32_t generation;
    uint32_t recovered_generation;

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 9, 8, &generation);
    check(ntasi_agx_queue_prepare(&store, 9, commands, commands, NULL, 0, &reservation) ==
              NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_arm(&store, reservation.token) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_publish(&store, reservation.token) == NTASI_AGX_QUEUE_OK,
          "publish work for invalid-stamp test");
    check(ntasi_agx_queue_complete_slot(&store, reservation.event_slot[1],
                                         reservation.target_stamp[1] + 0x100) ==
              NTASI_AGX_QUEUE_ERR_FAULTED,
          "completion beyond published target faults queue");
    check(ntasi_agx_queue_prepare(&store, 9, commands, commands, NULL, 0, &reservation) ==
              NTASI_AGX_QUEUE_ERR_FAULTED,
          "faulted queue rejects new work");
    check(ntasi_agx_queue_recover(&store, 9, &recovered_generation) ==
              NTASI_AGX_QUEUE_ERR_BUSY,
          "recovery waits for failed outcome cleanup");
    check(ntasi_agx_queue_take_outcome(&store, &outcome) == NTASI_AGX_QUEUE_OK,
          "invalid stamp produces failed outcome");
    check(!outcome.succeeded && outcome.fault == NTASI_AGX_QUEUE_FAULT_INVALID_STAMP,
          "failed outcome preserves invalid-stamp cause");
    check(ntasi_agx_queue_recover(&store, 9, &recovered_generation) ==
              NTASI_AGX_QUEUE_OK,
          "queue recovers after cleanup");
    check(recovered_generation == generation + 1, "recovery increments generation");
}

static void test_whole_gpu_halt_resume_preserves_ring_epoch(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation failed;
    struct ntasi_agx_queue_reservation replacement;
    struct ntasi_agx_queue_outcome outcome;
    uint32_t commands[3] = {2, 0, 1};
    uint32_t next[3] = {1, 0, 1};
    uint32_t generation;
    uint32_t vertex_wptr;
    uint32_t compute_wptr;

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 17, 8, &generation);
    check(ntasi_agx_queue_prepare(
              &store, 17, commands, commands, NULL, 0, &failed) ==
              NTASI_AGX_QUEUE_OK &&
          ntasi_agx_queue_arm(&store, failed.token) == NTASI_AGX_QUEUE_OK &&
          ntasi_agx_queue_publish(&store, failed.token) ==
              NTASI_AGX_QUEUE_OK,
          "publish mixed-pipe work before whole-GPU halt");
    vertex_wptr = failed.end_wptr[0];
    compute_wptr = failed.end_wptr[2];

    check(ntasi_agx_queue_fail(
              &store, 17, NTASI_AGX_QUEUE_FAULT_RESET) ==
              NTASI_AGX_QUEUE_OK,
          "whole-GPU halt fails old queue epoch");
    check(ntasi_agx_queue_resume_after_halt(&store, 17) ==
              NTASI_AGX_QUEUE_ERR_BUSY,
          "halt resume refuses before old outcome is consumed");
    check(ntasi_agx_queue_take_outcome(&store, &outcome) ==
              NTASI_AGX_QUEUE_OK &&
          !outcome.succeeded && outcome.token == failed.token,
          "whole-GPU halt drains exact old outcome");
    check(ntasi_agx_queue_resume_after_halt(&store, 17) ==
              NTASI_AGX_QUEUE_OK,
          "halt resume reopens drained retained queue");
    check(store.queues[16].generation == generation,
          "halt resume preserves persistent queue generation");

    check(ntasi_agx_queue_prepare(
              &store, 17, next, next, NULL, 0, &replacement) ==
              NTASI_AGX_QUEUE_OK,
          "retained queue accepts replacement work");
    check(replacement.start_wptr[0] == vertex_wptr &&
          replacement.start_wptr[2] == compute_wptr,
          "retained queue continues at post-fault ring pointers");
    check((replacement.new_pipe_mask & 0x5u) == 0x5u,
          "first post-halt work re-registers each used pipe");
    check(replacement.target_stamp[0] ==
              ntasi_agx_stamp_next(failed.target_stamp[0]) &&
          replacement.target_stamp[2] ==
              ntasi_agx_stamp_next(failed.target_stamp[2]),
          "post-halt events advance beyond discarded stamp baselines");
}

static void test_fail_phase_rules(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_queue_outcome outcome;
    struct ntasi_agx_queue_sync sync = timeline_sync(22, 4);
    uint32_t commands[3] = {1, 0, 0};
    uint32_t generation;

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 1, 8, &generation);
    check(ntasi_agx_queue_prepare(&store, 1, commands, commands, &sync, 1, &reservation) ==
              NTASI_AGX_QUEUE_OK,
          "prepare unarmed failure case");
    check(ntasi_agx_queue_fail(&store, 1, NTASI_AGX_QUEUE_FAULT_RESET) ==
              NTASI_AGX_QUEUE_OK,
          "queue reset rolls back unarmed reservation");
    check(ntasi_agx_queue_take_outcome(&store, &outcome) == NTASI_AGX_QUEUE_ERR_NOT_FOUND,
          "unmaterialized reservation has no externally visible outcome");
    check(ntasi_agx_queue_recover(&store, 1, &generation) == NTASI_AGX_QUEUE_OK,
          "recover after unarmed rollback");

    check(ntasi_agx_queue_prepare(&store, 1, commands, commands, &sync, 1, &reservation) ==
              NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_arm(&store, reservation.token) == NTASI_AGX_QUEUE_OK,
          "prepare and arm failure case");
    check(ntasi_agx_queue_fail(&store, 1, NTASI_AGX_QUEUE_FAULT_TRANSPORT) ==
              NTASI_AGX_QUEUE_OK,
          "armed transaction fails explicitly");
    check(ntasi_agx_queue_peek_outcome(&store, &outcome) ==
                  NTASI_AGX_QUEUE_OK &&
              store.queues[0].live_records == 1 &&
              outcome.token == reservation.token && !outcome.succeeded,
          "peek copies oldest outcome without consuming ownership");
    check(ntasi_agx_queue_take_outcome(&store, &outcome) == NTASI_AGX_QUEUE_OK &&
              !outcome.succeeded && outcome.fault == NTASI_AGX_QUEUE_FAULT_TRANSPORT &&
              outcome.out_sync_count == 1 && outcome.out_syncs[0].handle == 22,
          "armed failure carries materialized sync to failure completion");
}

static void test_failed_slot_reuse_rejects_late_completion(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation failed;
    struct ntasi_agx_queue_reservation replacement;
    struct ntasi_agx_queue_outcome outcome;
    uint32_t commands[3] = {2, 0, 0};
    uint32_t one[3] = {1, 0, 0};
    uint32_t generation;
    uint8_t slot;

    ntasi_agx_queue_store_init(&store);
    create_queue(&store, 1, 8, &generation);
    check(ntasi_agx_queue_prepare(&store, 1, commands, commands, NULL, 0, &failed) ==
              NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_arm(&store, failed.token) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_publish(&store, failed.token) == NTASI_AGX_QUEUE_OK,
          "publish work before slot-reuse fault");
    slot = failed.event_slot[0];
    check(ntasi_agx_queue_fail(&store, 1, NTASI_AGX_QUEUE_FAULT_RESET) ==
              NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_take_outcome(&store, &outcome) == NTASI_AGX_QUEUE_OK,
          "fault and drain old generation");
    check(ntasi_agx_queue_recover(&store, 1, &generation) == NTASI_AGX_QUEUE_OK,
          "recover queue for slot reuse");
    check(ntasi_agx_queue_prepare(&store, 1, one, one, NULL, 0, &replacement) ==
              NTASI_AGX_QUEUE_OK &&
              replacement.event_slot[0] == slot,
          "replacement generation reuses exact event slot");
    check(replacement.target_stamp[0] == ntasi_agx_stamp_next(failed.target_stamp[0]),
          "replacement target starts beyond all discarded stamps");
    check(ntasi_agx_queue_arm(&store, replacement.token) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_publish(&store, replacement.token) == NTASI_AGX_QUEUE_OK,
          "publish replacement generation");
    check(ntasi_agx_queue_complete_slot(&store, slot, failed.target_stamp[0]) ==
              NTASI_AGX_QUEUE_OK,
          "late discarded-generation IRQ is an inert duplicate");
    check(ntasi_agx_queue_take_outcome(&store, &outcome) == NTASI_AGX_QUEUE_ERR_NOT_FOUND,
          "late IRQ cannot retire replacement work");
    check(ntasi_agx_queue_complete_slot(&store, slot, replacement.target_stamp[0]) ==
              NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_take_outcome(&store, &outcome) == NTASI_AGX_QUEUE_OK &&
              outcome.token == replacement.token && outcome.succeeded,
          "replacement retires only at its own target stamp");
}

static void test_event_slot_exhaustion_is_atomic(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation reservations[NTASI_AGX_QUEUE_EVENT_SLOTS];
    struct ntasi_agx_queue_reservation extra;
    uint32_t commands[3] = {1, 0, 0};
    uint32_t generation;
    uint32_t i;

    ntasi_agx_queue_store_init(&store);
    for (i = 0; i < NTASI_AGX_QUEUE_EVENT_SLOTS; i++) {
        create_queue(&store, i + 1, 8, &generation);
        check(ntasi_agx_queue_prepare(&store, i + 1, commands, commands, NULL, 0,
                                       &reservations[i]) == NTASI_AGX_QUEUE_OK,
              "fill event slot table");
    }
    create_queue(&store, NTASI_AGX_QUEUE_EVENT_SLOTS + 1, 8, &generation);
    check(ntasi_agx_queue_prepare(&store, NTASI_AGX_QUEUE_EVENT_SLOTS + 1, commands,
                                   commands, NULL, 0, &extra) == NTASI_AGX_QUEUE_ERR_NO_SPACE,
          "event slot exhaustion rejects whole reservation");
    check(store.queues[NTASI_AGX_QUEUE_EVENT_SLOTS].prepared_record ==
              NTASI_AGX_QUEUE_NO_RECORD,
          "failed slot allocation leaves no prepared transaction");
    check(ntasi_agx_queue_abort(&store, reservations[0].token) == NTASI_AGX_QUEUE_OK,
          "release one occupied event slot");
    check(ntasi_agx_queue_prepare(&store, NTASI_AGX_QUEUE_EVENT_SLOTS + 1, commands,
                                   commands, NULL, 0, &extra) == NTASI_AGX_QUEUE_OK,
          "freed event slot is reusable");
}

static void test_argument_guards(void)
{
    struct ntasi_agx_queue_store store;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_queue_sync invalid_binary = {
        .kind = NTASI_AGX_QUEUE_SYNC_BINARY,
        .handle = 1,
        .point = 1,
    };
    uint32_t none[3] = {0, 0, 0};
    uint32_t one[3] = {1, 0, 0};
    uint32_t generation;

    ntasi_agx_queue_store_init(&store);
    check(ntasi_agx_queue_create(&store, 0, 8, &generation) ==
              NTASI_AGX_QUEUE_ERR_ARGUMENT,
          "queue id zero rejected");
    check(ntasi_agx_queue_create(&store, 1, 1, &generation) ==
              NTASI_AGX_QUEUE_ERR_ARGUMENT,
          "degenerate ring rejected");
    create_queue(&store, 1, 8, &generation);
    check(ntasi_agx_queue_prepare(&store, 1, none, none, NULL, 0, &reservation) ==
              NTASI_AGX_QUEUE_ERR_ARGUMENT,
          "empty hardware transaction rejected");
    check(ntasi_agx_queue_prepare(&store, 1, one, none, NULL, 0, &reservation) ==
              NTASI_AGX_QUEUE_ERR_ARGUMENT,
          "ring commands without a completion event rejected");
    check(ntasi_agx_queue_prepare(&store, 1, none, one, NULL, 0, &reservation) ==
              NTASI_AGX_QUEUE_ERR_ARGUMENT,
          "events without ring commands rejected");
    check(ntasi_agx_queue_prepare(&store, 1, one, one, &invalid_binary, 1, &reservation) ==
              NTASI_AGX_QUEUE_ERR_ARGUMENT,
          "binary output sync with nonzero point rejected");
    check(ntasi_agx_queue_complete_slot(&store, NTASI_AGX_QUEUE_EVENT_SLOTS, 0) ==
              NTASI_AGX_QUEUE_ERR_ARGUMENT,
          "out-of-range event slot rejected");
}

int main(void)
{
    test_abort_before_arm();
    test_retained_arm_unarm_and_prior_query();
    test_multpipe_completion_transaction();
    test_ring_backpressure_and_reuse();
    test_idle_event_reuse_does_not_reregister_workqueue();
    test_prior_dependency_snapshot();
    test_stamp_window_backpressure();
    test_invalid_stamp_fault_and_recovery();
    test_whole_gpu_halt_resume_preserves_ring_epoch();
    test_fail_phase_rules();
    test_failed_slot_reuse_rejects_late_completion();
    test_event_slot_exhaustion_is_atomic();
    test_argument_guards();
    printf("agx-queue: transactional submission/completion/recovery contract passed\n");
    return 0;
}
