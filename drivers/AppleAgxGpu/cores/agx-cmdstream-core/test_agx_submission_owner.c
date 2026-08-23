/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_submission_owner.h"
#include "agx_submission_arm.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static void test_owner_lifecycle(void)
{
    struct ntasi_agx_submission_owner_store store;
    uint32_t slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    uint32_t outcome_slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;

    ntasi_agx_submission_owner_store_init(&store);
    check(ntasi_agx_submission_owner_register(&store, 17, 3, 2, &slot) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK &&
              slot == 0 &&
              ntasi_agx_submission_owner_validate_prepared(
                  &store, slot, 17, 3, 2) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK,
          "register exact prepared owner");
    check(ntasi_agx_submission_owner_arm(&store, slot, 17) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK &&
              ntasi_agx_submission_owner_unarm(&store, slot, 17) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK &&
              ntasi_agx_submission_owner_arm(&store, slot, 17) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK,
          "owner arm is reversibly staged");
    check(ntasi_agx_submission_owner_mark_outcome(
              &store, 17, 3, 2, false,
              NTASI_AGX_QUEUE_FAULT_TRANSPORT, &outcome_slot) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK &&
              outcome_slot == slot &&
              ntasi_agx_submission_owner_mark_outcome(
                  &store, 17, 3, 2, false,
                  NTASI_AGX_QUEUE_FAULT_TRANSPORT, &outcome_slot) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK,
          "exact terminal outcome is idempotent");
    check(ntasi_agx_submission_owner_mark_outcome(
              &store, 17, 3, 2, true, NTASI_AGX_QUEUE_FAULT_NONE,
              &outcome_slot) == NTASI_AGX_SUBMISSION_OWNER_ERR_STALE,
          "conflicting retry cannot rewrite outcome");
    check(ntasi_agx_submission_owner_release_terminal(&store, slot, 17) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK &&
              store.records[slot].state == NTASI_AGX_SUBMISSION_OWNER_FREE,
          "terminal owner releases exactly once");
}

static void test_identity_and_capacity(void)
{
    struct ntasi_agx_submission_owner_store store;
    uint32_t slot;
    uint32_t i;

    ntasi_agx_submission_owner_store_init(&store);
    check(ntasi_agx_submission_owner_register(&store, 1, 1, 1, &slot) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK &&
              ntasi_agx_submission_owner_validate_prepared(
                  &store, slot, 1, 1, 2) ==
                  NTASI_AGX_SUBMISSION_OWNER_ERR_STALE &&
              ntasi_agx_submission_owner_arm(&store, slot, 2) ==
                  NTASI_AGX_SUBMISSION_OWNER_ERR_STALE &&
              ntasi_agx_submission_owner_abort(&store, slot, 1) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK,
          "generation and token identity cannot drift");
    for (i = 0; i < NTASI_AGX_SUBMISSION_OWNER_MAX; i++)
        check(ntasi_agx_submission_owner_register(
                  &store, (uint64_t)i + UINT64_C(100),
                  (i % NTASI_AGX_QUEUE_MAX_LOGICAL) + 1u, 1, &slot) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK,
              "fill owner registry");
    check(ntasi_agx_submission_owner_register(
              &store, UINT64_C(1000), 1, 1, &slot) ==
                  NTASI_AGX_SUBMISSION_OWNER_ERR_NO_SPACE,
          "full registry fails without replacing an owner");
}

static void test_terminal_dispatch_order(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_kmd_syncobj_store syncs;
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_queue_outcome outcome;
    struct ntasi_agx_queue_outcome taken;
    struct ntasi_agx_queue_sync queue_output;
    struct ntasi_kmd_syncobj_output output;
    struct ntasi_agx_submission_arm_transaction *arm;
    uint32_t commands[NTASI_AGX_QUEUE_PIPE_COUNT] = {1, 0, 0};
    uint32_t generation = 0;
    uint32_t handle = 0;
    uint32_t owner_slot;

    arm = calloc(1, sizeof(*arm));
    check(arm != NULL, "allocate terminal-dispatch arm transaction");
    ntasi_agx_queue_store_init(&queues);
    ntasi_kmd_syncobj_store_init(&syncs);
    ntasi_agx_submission_owner_store_init(&owners);
    check(ntasi_agx_queue_create(&queues, 4, 8, &generation) ==
                  NTASI_AGX_QUEUE_OK &&
              ntasi_kmd_syncobj_create(
                  &syncs, NTASI_KMD_SYNCOBJ_BINARY,
                  NTASI_KMD_SYNCOBJ_CREATE_SIGNALED, &handle) ==
                  NTASI_KMD_SYNCOBJ_OK,
          "create terminal-dispatch stores");
    output = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_BINARY, .handle = handle, .point = 0};
    queue_output = (struct ntasi_agx_queue_sync){
        .kind = NTASI_AGX_QUEUE_SYNC_BINARY, .handle = handle, .point = 0};
    check(ntasi_agx_queue_prepare(
              &queues, 4, commands, commands, &queue_output, 1,
              &reservation) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_submission_owner_register(
                  &owners, reservation.token, reservation.queue_id,
                  reservation.queue_generation, &owner_slot) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK &&
              ntasi_agx_submission_arm_prepare(
                  &queues, &syncs, reservation.token, &output, 1, arm) ==
                  NTASI_AGX_SUBMISSION_ARM_OK &&
              ntasi_agx_submission_owner_arm(
                  &owners, owner_slot, reservation.token) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK &&
              ntasi_agx_submission_arm_apply(&queues, &syncs, arm) ==
                  NTASI_AGX_SUBMISSION_ARM_OK,
          "owner exists before atomic queue arm");
    check(syncs.objects[handle - 1u].submission_refs == 1 &&
              ntasi_kmd_syncobj_destroy(&syncs, handle) ==
                  NTASI_KMD_SYNCOBJ_ERR_BUSY &&
              ntasi_agx_queue_publish(&queues, reservation.token) ==
                  NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_complete_slot(
                  &queues, reservation.event_slot[0],
                  reservation.target_stamp[0]) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_peek_outcome(&queues, &outcome) ==
                  NTASI_AGX_QUEUE_OK,
          "armed output remains pinned through firmware outcome");
    check(ntasi_agx_submission_owner_mark_outcome(
              &owners, outcome.token, outcome.queue_id,
              outcome.queue_generation, outcome.succeeded, outcome.fault,
              &owner_slot) == NTASI_AGX_SUBMISSION_OWNER_OK &&
              ntasi_kmd_syncobj_output_signal_many(&syncs, &output, 1) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_queue_take_outcome(&queues, &taken) ==
                  NTASI_AGX_QUEUE_OK &&
              taken.token == outcome.token &&
              ntasi_agx_submission_owner_release_terminal(
                  &owners, owner_slot, outcome.token) ==
                  NTASI_AGX_SUBMISSION_OWNER_OK,
          "terminal owner signals outputs before consuming queue outcome");
    check(syncs.objects[handle - 1u].binary_signaled &&
              syncs.objects[handle - 1u].submission_refs == 0 &&
              queues.queues[3].live_records == 0,
          "terminal dispatch leaves no fence or queue ownership behind");
    free(arm);
}

int main(void)
{
    test_owner_lifecycle();
    test_identity_and_capacity();
    test_terminal_dispatch_order();
    printf("agx-submission-owner: exact retryable token ownership passed\n");
    return 0;
}
