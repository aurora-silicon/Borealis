/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_submission_arm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static struct ntasi_agx_queue_record *find_record(
    struct ntasi_agx_queue_store *queues, uint64_t token)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; i++)
        if (queues->records[i].state != NTASI_AGX_QUEUE_RECORD_FREE &&
            queues->records[i].token == token)
            return &queues->records[i];
    return NULL;
}

static void setup(
    struct ntasi_agx_queue_store *queues,
    struct ntasi_kmd_syncobj_store *syncs,
    struct ntasi_agx_queue_reservation *reservation,
    struct ntasi_kmd_syncobj_output outputs[2])
{
    struct ntasi_agx_queue_sync queue_outputs[2];
    uint32_t commands[3] = {1, 0, 0};
    uint32_t generation;
    uint32_t binary = 0;
    uint32_t timeline = 0;

    ntasi_agx_queue_store_init(queues);
    ntasi_kmd_syncobj_store_init(syncs);
    check(ntasi_agx_queue_create(queues, 3, 0x500, &generation) ==
                  NTASI_AGX_QUEUE_OK &&
              ntasi_kmd_syncobj_create(
                  syncs, NTASI_KMD_SYNCOBJ_BINARY,
                  NTASI_KMD_SYNCOBJ_CREATE_SIGNALED, &binary) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_create(
                  syncs, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &timeline) ==
                  NTASI_KMD_SYNCOBJ_OK,
          "create cross-store arm fixture");
    outputs[0] = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_BINARY, .handle = binary, .point = 0};
    outputs[1] = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_TIMELINE, .handle = timeline, .point = 19};
    queue_outputs[0] = (struct ntasi_agx_queue_sync){
        .kind = NTASI_AGX_QUEUE_SYNC_BINARY, .handle = binary, .point = 0};
    queue_outputs[1] = (struct ntasi_agx_queue_sync){
        .kind = NTASI_AGX_QUEUE_SYNC_TIMELINE,
        .handle = timeline,
        .point = 19};
    check(ntasi_agx_queue_prepare(
              queues, 3, commands, commands, queue_outputs, 2,
              reservation) == NTASI_AGX_QUEUE_OK,
          "prepare exact queue output ledger");
}

static void test_atomic_arm(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_kmd_syncobj_store syncs;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_kmd_syncobj_output outputs[2];
    struct ntasi_agx_submission_arm_transaction *transaction;
    struct ntasi_agx_queue_record *record;

    transaction = calloc(1, sizeof(*transaction));
    check(transaction != NULL, "allocate arm transaction");
    setup(&queues, &syncs, &reservation, outputs);
    check(ntasi_agx_submission_arm_prepare(
              &queues, &syncs, reservation.token, outputs, 2,
              transaction) == NTASI_AGX_SUBMISSION_ARM_OK &&
              syncs.objects[outputs[0].handle - 1u].binary_signaled &&
              syncs.objects[outputs[1].handle - 1u].kind ==
                  NTASI_KMD_SYNCOBJ_UNTYPED,
          "arm prepare is mutation-free");
    check(ntasi_agx_submission_arm_apply(
              &queues, &syncs, transaction) ==
                  NTASI_AGX_SUBMISSION_ARM_OK,
          "atomically apply outputs and arm queue");
    record = find_record(&queues, reservation.token);
    check(record != NULL && record->state == NTASI_AGX_QUEUE_RECORD_ARMED &&
              !syncs.objects[outputs[0].handle - 1u].binary_signaled &&
              syncs.objects[outputs[1].handle - 1u].kind ==
                  NTASI_KMD_SYNCOBJ_TIMELINE &&
              syncs.objects[outputs[1].handle - 1u].submitted_point == 19 &&
              transaction->state == 0,
          "armed queue and materialized outputs commit together");
    free(transaction);
}

static void test_queue_drift_rolls_back_syncs(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_kmd_syncobj_store syncs;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_kmd_syncobj_output outputs[2];
    struct ntasi_agx_submission_arm_transaction *transaction;
    struct ntasi_agx_queue_record *record;
    uint64_t before_clock;

    transaction = calloc(1, sizeof(*transaction));
    check(transaction != NULL, "allocate rollback arm transaction");
    setup(&queues, &syncs, &reservation, outputs);
    before_clock = syncs.clock;
    check(ntasi_agx_submission_arm_prepare(
              &queues, &syncs, reservation.token, outputs, 2,
              transaction) == NTASI_AGX_SUBMISSION_ARM_OK,
          "prepare rollback fixture");
    record = find_record(&queues, reservation.token);
    check(record != NULL, "find prepared record");
    record->out_syncs[1].point++;
    check(ntasi_agx_submission_arm_apply(
              &queues, &syncs, transaction) ==
                  NTASI_AGX_SUBMISSION_ARM_ERR_QUEUE &&
              record->state == NTASI_AGX_QUEUE_RECORD_PREPARED &&
              syncs.clock == before_clock &&
              syncs.objects[outputs[0].handle - 1u].binary_signaled &&
              syncs.objects[outputs[1].handle - 1u].kind ==
                  NTASI_KMD_SYNCOBJ_UNTYPED &&
              ntasi_agx_submission_arm_abort(transaction) ==
                  NTASI_AGX_SUBMISSION_ARM_OK,
          "post-apply queue drift restores every sync object exactly");
    free(transaction);
}

static void test_sync_drift_preserves_prepared_queue(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_kmd_syncobj_store syncs;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_kmd_syncobj_output outputs[2];
    struct ntasi_agx_submission_arm_transaction *transaction;
    struct ntasi_agx_queue_record *record;

    transaction = calloc(1, sizeof(*transaction));
    check(transaction != NULL, "allocate sync-drift arm transaction");
    setup(&queues, &syncs, &reservation, outputs);
    check(ntasi_agx_submission_arm_prepare(
              &queues, &syncs, reservation.token, outputs, 2,
              transaction) == NTASI_AGX_SUBMISSION_ARM_OK,
          "prepare sync-drift fixture");
    check(ntasi_kmd_syncobj_signal(&syncs, outputs[0].handle) ==
              NTASI_KMD_SYNCOBJ_OK,
          "advance sync store after arm prepare");
    record = find_record(&queues, reservation.token);
    check(ntasi_agx_submission_arm_apply(
              &queues, &syncs, transaction) ==
                  NTASI_AGX_SUBMISSION_ARM_ERR_SYNC &&
              record != NULL &&
              record->state == NTASI_AGX_QUEUE_RECORD_PREPARED &&
              ntasi_agx_submission_arm_abort(transaction) ==
                  NTASI_AGX_SUBMISSION_ARM_OK,
          "sync drift leaves the queue prepared and transaction abortable");
    free(transaction);
}

int main(void)
{
    test_atomic_arm();
    test_queue_drift_rolls_back_syncs();
    test_sync_drift_preserves_prepared_queue();
    printf("agx-submission-arm: atomic mixed output + queue arm passed\n");
    return 0;
}
