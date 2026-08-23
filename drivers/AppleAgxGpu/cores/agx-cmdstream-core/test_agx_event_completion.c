/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_event_completion.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct ntasi_agx_event_completion_transaction
    completion_workspace;
#define ntasi_agx_event_completion_prepare(...) \
    ntasi_agx_event_completion_prepare(__VA_ARGS__, &completion_workspace)
#define ntasi_agx_event_completion_prepare_diagnostic(event, queues, owners, transaction, failure) \
    ntasi_agx_event_completion_prepare_diagnostic(                                         \
        event, queues, owners, transaction, &completion_workspace, failure)

struct submitted {
    struct ntasi_agx_queue_reservation reservation;
    uint32_t owner_slot;
};

static void check(int condition, const char *message)
{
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

static void event_flag(
    struct ntasi_agx_event_drain_transaction *event,
    const uint8_t *slots, const uint32_t *stamps, uint32_t count)
{
    uint32_t firing[4] = {0, 0, 0, 0};
    uint32_t i;

    memset(event, 0, sizeof(*event));
    event->state = 2u; /* interpreted, before reversible rptr publication */
    event->message_size = NTASI_AGX_EVENT_MSG_SIZE;
    event->result.kind = NTASI_AGX_EVENT_FLAG;
    event->result.fired_count = count;
    for (i = 0; i < count; i++) {
        check(slots[i] < NTASI_AGX_EVENT_SLOT_COUNT &&
                  (i == 0 || slots[i] > slots[i - 1u]),
              "test Flag slots are canonical");
        firing[slots[i] / 32u] |= UINT32_C(1) << (slots[i] % 32u);
        event->result.fired_slot[i] = slots[i];
        event->result.observed_stamp[i] = stamps[i];
    }
    store_u32le(event->message, NTASI_AGX_EVENT_FLAG);
    for (i = 0; i < 4u; i++)
        store_u32le(event->message + 4u + i * 4u, firing[i]);
}

static void event_terminal(
    struct ntasi_agx_event_drain_transaction *event,
    enum ntasi_agx_event_kind kind, uint32_t word1, uint32_t word2,
    uint32_t word3, uint32_t word4)
{
    memset(event, 0, sizeof(*event));
    event->state = 2u;
    event->message_size = NTASI_AGX_EVENT_MSG_SIZE;
    event->result.kind = kind;
    store_u32le(event->message, (uint32_t)kind);
    store_u32le(event->message + 0x04u, word1);
    store_u32le(event->message + 0x08u, word2);
    store_u32le(event->message + 0x0cu, word3);
    store_u32le(event->message + 0x10u, word4);
    if (kind == NTASI_AGX_EVENT_TIMEOUT) {
        event->result.timeout_counter = word1;
        event->result.timeout_unk = word2;
        event->result.timeout_slot = (int32_t)word3;
    } else if (kind == NTASI_AGX_EVENT_GROW_TVB) {
        event->result.grow_vm_id = word1;
        event->result.grow_buffer_id = word2;
        event->result.grow_counter = word3;
    } else if (kind == NTASI_AGX_EVENT_CHANNEL_ERROR) {
        event->result.channel_error_type = word1;
        event->result.channel_pipe_type = word2;
        event->result.channel_event_slot = word3;
        event->result.channel_event_value = word4;
        event->result.fired_count = 1u;
        event->result.fired_slot[0] = (uint8_t)word3;
        event->result.channel_observed_stamp = word4 - 0x100u;
        event->result.observed_stamp[0] =
            event->result.channel_observed_stamp;
    }
}

static void init_stores(
    struct ntasi_agx_queue_store *queues,
    struct ntasi_agx_submission_owner_store *owners)
{
    ntasi_agx_queue_store_init(queues);
    ntasi_agx_submission_owner_store_init(owners);
}

static struct submitted prepare_submission(
    struct ntasi_agx_queue_store *queues,
    struct ntasi_agx_submission_owner_store *owners, uint32_t queue_id,
    uint32_t generation, const uint32_t command_count[3], bool publish)
{
    struct submitted submitted;

    memset(&submitted, 0, sizeof(submitted));
    check(ntasi_agx_queue_prepare(
              queues, queue_id, command_count, command_count, NULL, 0,
              &submitted.reservation) == NTASI_AGX_QUEUE_OK,
          "prepare queue submission");
    check(submitted.reservation.queue_generation == generation,
          "reservation generation matches queue");
    check(ntasi_agx_submission_owner_register(
              owners, submitted.reservation.token, queue_id, generation,
              &submitted.owner_slot) == NTASI_AGX_SUBMISSION_OWNER_OK,
          "register completion owner");
    if (publish) {
        check(ntasi_agx_queue_arm(queues, submitted.reservation.token) ==
                  NTASI_AGX_QUEUE_OK &&
                  ntasi_agx_submission_owner_arm(
                      owners, submitted.owner_slot,
                      submitted.reservation.token) ==
                      NTASI_AGX_SUBMISSION_OWNER_OK &&
                  ntasi_agx_queue_publish(
                      queues, submitted.reservation.token) ==
                      NTASI_AGX_QUEUE_OK,
              "arm and publish queue submission");
    }
    return submitted;
}

static uint32_t create_queue(struct ntasi_agx_queue_store *queues,
                             uint32_t queue_id)
{
    uint32_t generation;

    check(ntasi_agx_queue_create(queues, queue_id, 32u, &generation) ==
              NTASI_AGX_QUEUE_OK,
          "create queue");
    return generation;
}

static void test_flag_success_owner_retirement(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_event_completion_transaction transaction;
    struct ntasi_agx_event_drain_transaction event;
    struct ntasi_agx_queue_outcome outcome;
    const uint32_t commands[3] = {0, 2, 0};
    struct submitted submitted;
    uint32_t generation;
    uint8_t slot;
    uint32_t stamp;

    init_stores(&queues, &owners);
    generation = create_queue(&queues, 7u);
    submitted = prepare_submission(
        &queues, &owners, 7u, generation, commands, true);
    slot = submitted.reservation.event_slot[1];
    stamp = submitted.reservation.target_stamp[1];
    event_flag(&event, &slot, &stamp, 1u);

    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.progress_count == 1u &&
              transaction.action_count == 1u &&
              transaction.actions[0].kind ==
                  NTASI_AGX_EVENT_COMPLETION_ACTION_SUCCESS,
          "plan exact Flag progress and owner success");
    check(ntasi_agx_event_completion_apply(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK,
          "apply Flag completion");
    check(owners.records[submitted.owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_TERMINAL &&
              owners.records[submitted.owner_slot].succeeded &&
              owners.records[submitted.owner_slot].fault ==
                  NTASI_AGX_QUEUE_FAULT_NONE,
          "matching completion owner becomes successful terminal");
    check(ntasi_agx_queue_peek_outcome(&queues, &outcome) ==
                  NTASI_AGX_QUEUE_OK &&
              outcome.token == submitted.reservation.token &&
              outcome.succeeded,
          "queue exposes same successful outcome");
    check(ntasi_agx_event_completion_apply(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_STATE,
          "applied intake cannot replay");
}

static void test_duplicate_stale_and_multislot_progress(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_event_completion_transaction transaction;
    struct ntasi_agx_event_drain_transaction event;
    const uint32_t commands[3] = {1, 1, 0};
    struct submitted submitted;
    uint8_t slots[2];
    uint32_t stamps[2];
    uint32_t generation;

    init_stores(&queues, &owners);
    generation = create_queue(&queues, 8u);
    submitted = prepare_submission(
        &queues, &owners, 8u, generation, commands, true);

    slots[0] = submitted.reservation.event_slot[0];
    stamps[0] = submitted.reservation.target_stamp[0];
    event_flag(&event, slots, stamps, 1u);
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.action_count == 0u &&
              ntasi_agx_event_completion_apply(
                  &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK,
          "first pipe progresses without premature retirement");

    slots[0] = submitted.reservation.event_slot[0];
    slots[1] = submitted.reservation.event_slot[1];
    stamps[0] = submitted.reservation.target_stamp[0];
    stamps[1] = submitted.reservation.target_stamp[1];
    if (slots[1] < slots[0]) {
        uint8_t swap_slot = slots[0];
        uint32_t swap_stamp = stamps[0];

        slots[0] = slots[1];
        slots[1] = swap_slot;
        stamps[0] = stamps[1];
        stamps[1] = swap_stamp;
    }
    event_flag(&event, slots, stamps, 2u);
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.duplicate_count == 1u &&
              transaction.progress_count == 1u &&
              transaction.action_count == 1u &&
              ntasi_agx_event_completion_apply(
                  &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK,
          "duplicate slot is idempotent while second pipe retires owner");

    slots[0] = 127u;
    stamps[0] = UINT32_C(0x7f000100);
    event_flag(&event, slots, stamps, 1u);
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.stale_count == 1u &&
              transaction.action_count == 0u &&
              ntasi_agx_event_completion_apply(
                  &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK,
          "released or unknown Event slot is stale and cannot retire work");
}

static void test_invalid_stamp_faults_matching_queue(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_event_completion_transaction transaction;
    struct ntasi_agx_event_drain_transaction event;
    struct ntasi_agx_queue_outcome outcome;
    const uint32_t commands[3] = {0, 1, 0};
    struct submitted submitted;
    uint32_t generation;
    uint8_t slot;
    uint32_t stamp;

    init_stores(&queues, &owners);
    generation = create_queue(&queues, 9u);
    submitted = prepare_submission(
        &queues, &owners, 9u, generation, commands, true);
    slot = submitted.reservation.event_slot[1];
    stamp = ntasi_agx_stamp_next(submitted.reservation.target_stamp[1]);
    event_flag(&event, &slot, &stamp, 1u);

    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.invalid_count == 1u &&
              transaction.action_count == 1u &&
              transaction.actions[0].kind ==
                  NTASI_AGX_EVENT_COMPLETION_ACTION_FAILURE &&
              transaction.actions[0].fault ==
                  NTASI_AGX_QUEUE_FAULT_INVALID_STAMP,
          "beyond-published stamp plans fail-closed queue outcome");
    check(ntasi_agx_event_completion_apply(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              owners.records[submitted.owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_TERMINAL &&
              !owners.records[submitted.owner_slot].succeeded &&
              owners.records[submitted.owner_slot].fault ==
                  NTASI_AGX_QUEUE_FAULT_INVALID_STAMP,
          "invalid stamp faults exactly matching owner");
    check(ntasi_agx_queue_peek_outcome(&queues, &outcome) ==
                  NTASI_AGX_QUEUE_OK &&
              !outcome.succeeded &&
              outcome.fault == NTASI_AGX_QUEUE_FAULT_INVALID_STAMP,
          "invalid stamp queue outcome matches owner outcome");
}

static void test_owner_tamper_and_grow_is_not_completion(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_event_completion_transaction transaction;
    struct ntasi_agx_event_completion_transaction before;
    struct ntasi_agx_event_completion_owner_failure failure;
    struct ntasi_agx_event_drain_transaction event;
    struct ntasi_agx_submission_owner_record saved_owner;
    const uint32_t commands[3] = {1, 0, 0};
    struct submitted submitted;
    uint32_t generation;
    uint8_t slot;
    uint32_t stamp;

    init_stores(&queues, &owners);
    generation = create_queue(&queues, 3u);
    submitted = prepare_submission(
        &queues, &owners, 3u, generation, commands, true);
    slot = submitted.reservation.event_slot[0];
    stamp = submitted.reservation.target_stamp[0];
    event_flag(&event, &slot, &stamp, 1u);
    owners.records[submitted.owner_slot].queue_generation++;
    memset(&transaction, 0xa5, sizeof(transaction));
    before = transaction;
    check(ntasi_agx_event_completion_prepare_diagnostic(
              &event, &queues, &owners, &transaction, &failure) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_OWNER &&
              memcmp(&transaction, &before, sizeof(transaction)) == 0 &&
              failure.reason ==
                  NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_IDENTITY_MISMATCH &&
              failure.action_token == submitted.reservation.token &&
              failure.action_queue_id == 3u &&
              failure.action_queue_generation == generation &&
              failure.action_kind ==
                  NTASI_AGX_EVENT_COMPLETION_ACTION_SUCCESS &&
              failure.action_fault == NTASI_AGX_QUEUE_FAULT_NONE &&
              failure.token_match_count == 1u &&
              failure.matches[0].slot == submitted.owner_slot &&
              failure.matches[0].queue_generation == generation + 1u &&
              failure.queue_record_slot == 0u &&
              failure.queue_record_state ==
                  NTASI_AGX_QUEUE_RECORD_PUBLISHED &&
              failure.queue_record_pipe_mask ==
                  submitted.reservation.pipe_mask &&
              failure.queue_record_target_stamp[0] == stamp,
          "identity mismatch is diagnosed without changing transaction");
    owners.records[submitted.owner_slot].queue_generation--;

    saved_owner = owners.records[submitted.owner_slot];
    memset(&owners.records[submitted.owner_slot], 0,
           sizeof(owners.records[submitted.owner_slot]));
    check(ntasi_agx_event_completion_prepare_diagnostic(
              &event, &queues, &owners, &transaction, &failure) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_OWNER &&
              failure.reason ==
                  NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_NOT_FOUND &&
              failure.token_match_count == 0u &&
              failure.matches[0].slot ==
                  NTASI_AGX_SUBMISSION_OWNER_NO_SLOT,
          "missing owner is distinguished from identity mismatch");
    owners.records[submitted.owner_slot] = saved_owner;

    owners.records[submitted.owner_slot].state =
        NTASI_AGX_SUBMISSION_OWNER_PREPARED;
    check(ntasi_agx_event_completion_prepare_diagnostic(
              &event, &queues, &owners, &transaction, &failure) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_OWNER &&
              failure.reason ==
                  NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_BAD_STATE &&
              failure.matches[0].state ==
                  NTASI_AGX_SUBMISSION_OWNER_PREPARED,
          "wrong live owner state has a stable diagnosis");
    owners.records[submitted.owner_slot] = saved_owner;

    owners.records[submitted.owner_slot].state =
        NTASI_AGX_SUBMISSION_OWNER_TERMINAL;
    owners.records[submitted.owner_slot].succeeded = false;
    owners.records[submitted.owner_slot].fault =
        NTASI_AGX_QUEUE_FAULT_TRANSPORT;
    check(ntasi_agx_event_completion_prepare_diagnostic(
              &event, &queues, &owners, &transaction, &failure) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_OWNER &&
              failure.reason ==
                  NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_TERMINAL_OUTCOME_MISMATCH &&
              failure.matches[0].state ==
                  NTASI_AGX_SUBMISSION_OWNER_TERMINAL &&
              failure.matches[0].fault == NTASI_AGX_QUEUE_FAULT_TRANSPORT,
          "terminal outcome mismatch is distinct from bad state");
    owners.records[submitted.owner_slot] = saved_owner;

    {
        uint32_t duplicate_slot = submitted.owner_slot + 1u;

        check(duplicate_slot < NTASI_AGX_SUBMISSION_OWNER_MAX &&
                  owners.records[duplicate_slot].state ==
                      NTASI_AGX_SUBMISSION_OWNER_FREE,
              "duplicate-owner test has a free slot");
        owners.records[duplicate_slot] = saved_owner;
        check(ntasi_agx_event_completion_prepare_diagnostic(
                  &event, &queues, &owners, &transaction, &failure) ==
                      NTASI_AGX_EVENT_COMPLETION_ERR_OWNER &&
                  failure.reason ==
                      NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_DUP_TOKEN &&
                  failure.token_match_count == 2u &&
                  failure.matches[0].slot == submitted.owner_slot &&
                  failure.matches[1].slot == duplicate_slot &&
                  failure.matches[1].token == submitted.reservation.token,
              "duplicate token captures both conflicting owner records");
        memset(&owners.records[duplicate_slot], 0,
               sizeof(owners.records[duplicate_slot]));
    }

    check((int)NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_DUP_TOKEN == 1 &&
              (int)NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_NOT_FOUND == 2 &&
              (int)NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_IDENTITY_MISMATCH == 3 &&
              (int)NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_BAD_STATE == 4 &&
              (int)NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_TERMINAL_OUTCOME_MISMATCH == 5,
          "owner failure reason numbering is append-only");
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK,
          "prepare restored owner identity");
    owners.records[submitted.owner_slot].queue_id++;
    check(ntasi_agx_event_completion_apply(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_STATE,
          "ledger mutation between prepare and apply fails closed");
    owners.records[submitted.owner_slot].queue_id--;
    transaction.actions[0].token++;
    check(ntasi_agx_event_completion_apply(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER,
          "prepared action mutation is detected before ledger mutation");

    event_terminal(&event, NTASI_AGX_EVENT_GROW_TVB, 1u, 2u, 3u, 0u);
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_UNSUPPORTED,
          "GrowTVB is buffer management and cannot complete submissions");
}

static void test_fault_fails_all_live_queues_exactly_once(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_event_completion_transaction transaction;
    struct ntasi_agx_event_drain_transaction event;
    struct ntasi_agx_queue_outcome outcome;
    const uint32_t commands[3] = {1, 0, 0};
    struct submitted first;
    struct submitted second;
    uint32_t first_generation;
    uint32_t second_generation;

    init_stores(&queues, &owners);
    first_generation = create_queue(&queues, 11u);
    second_generation = create_queue(&queues, 12u);
    first = prepare_submission(
        &queues, &owners, 11u, first_generation, commands, true);
    second = prepare_submission(
        &queues, &owners, 12u, second_generation, commands, true);
    event_terminal(&event, NTASI_AGX_EVENT_FAULT, 0u, 0u, 0u, 0u);

    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.action_count == 2u &&
              transaction.fault_queue[10] ==
                  NTASI_AGX_QUEUE_FAULT_FIRMWARE &&
              transaction.fault_queue[11] ==
                  NTASI_AGX_QUEUE_FAULT_FIRMWARE,
          "Fault plans every hardware-live queue");
    check(ntasi_agx_event_completion_apply(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              owners.records[first.owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_TERMINAL &&
              owners.records[second.owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_TERMINAL,
          "Fault terminalizes every matching owner exactly once");
    check(ntasi_agx_queue_peek_outcome(&queues, &outcome) ==
                  NTASI_AGX_QUEUE_OK &&
              !outcome.succeeded &&
              outcome.fault == NTASI_AGX_QUEUE_FAULT_FIRMWARE,
          "Fault exposes failure outcome for output dispatch");

    event_terminal(&event, NTASI_AGX_EVENT_FAULT, 0u, 0u, 0u, 0u);
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.action_count == 0u &&
              ntasi_agx_event_completion_abort(&transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              ntasi_agx_event_completion_apply(
                  &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_STATE,
          "duplicate Fault is abortable and cannot apply after rollback");
    event.result.kind = NTASI_AGX_EVENT_TIMEOUT;
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER,
          "Fault decoded/result kind drift is tamper");
}

static void test_timeout_distinguishes_culprit_and_killed_queues(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_event_completion_transaction transaction;
    struct ntasi_agx_event_drain_transaction event;
    const uint32_t render[3] = {0, 1, 0};
    const uint32_t compute[3] = {0, 0, 1};
    struct submitted culprit;
    struct submitted killed;
    uint32_t culprit_generation;
    uint32_t killed_generation;

    init_stores(&queues, &owners);
    culprit_generation = create_queue(&queues, 21u);
    killed_generation = create_queue(&queues, 22u);
    culprit = prepare_submission(
        &queues, &owners, 21u, culprit_generation, render, true);
    killed = prepare_submission(
        &queues, &owners, 22u, killed_generation, compute, true);
    event_terminal(
        &event, NTASI_AGX_EVENT_TIMEOUT, 7u, 0x55u,
        culprit.reservation.event_slot[1], 0u);

    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.action_count == 2u &&
              transaction.fault_queue[20] ==
                  NTASI_AGX_QUEUE_FAULT_TIMEOUT &&
              transaction.fault_queue[21] == NTASI_AGX_QUEUE_FAULT_RESET,
          "Timeout distinguishes culprit from Asahi Killed peers");
    check(ntasi_agx_event_completion_apply(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              owners.records[culprit.owner_slot].fault ==
                  NTASI_AGX_QUEUE_FAULT_TIMEOUT &&
              owners.records[killed.owner_slot].fault ==
                  NTASI_AGX_QUEUE_FAULT_RESET,
          "Timeout publishes terminal culprit and peer outcomes");
    event_terminal(
        &event, NTASI_AGX_EVENT_TIMEOUT, 7u, 0x55u,
        culprit.reservation.event_slot[1], 0u);
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.action_count == 0u &&
              ntasi_agx_event_completion_apply(
                  &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK,
          "duplicate Timeout is an exact no-op");
    event_terminal(&event, NTASI_AGX_EVENT_TIMEOUT, 8u, 0x66u,
                   UINT32_MAX, 0u);
    event.result.timeout_counter++;
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER,
          "Timeout decoded/result payload drift is tamper");
}

static void test_terminal_event_cannot_revoke_host_prepared_work(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_event_completion_transaction transaction;
    struct ntasi_agx_event_completion_transaction before;
    struct ntasi_agx_event_drain_transaction event;
    const uint32_t commands[3] = {1, 0, 0};
    uint32_t generation;

    init_stores(&queues, &owners);
    generation = create_queue(&queues, 41u);
    (void)prepare_submission(
        &queues, &owners, 41u, generation, commands, true);
    (void)prepare_submission(
        &queues, &owners, 41u, generation, commands, false);
    event_terminal(&event, NTASI_AGX_EVENT_FAULT, 0u, 0u, 0u, 0u);
    memset(&transaction, 0x4d, sizeof(transaction));
    before = transaction;
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_STATE &&
              memcmp(&transaction, &before, sizeof(transaction)) == 0,
          "terminal event cannot revoke a host-only prepared transaction");
}

static void test_channel_error_targets_slot_pipe_and_value(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_event_completion_transaction transaction;
    struct ntasi_agx_event_drain_transaction event;
    const uint32_t compute[3] = {0, 0, 1};
    const uint32_t render[3] = {0, 1, 0};
    struct submitted affected;
    struct submitted survivor;
    uint32_t affected_generation;
    uint32_t survivor_generation;
    uint8_t slot;
    uint32_t value;
    struct submitted later;
    uint32_t probe_reservation[3] = {0, 0, 1};
    struct ntasi_agx_queue_reservation probe;

    init_stores(&queues, &owners);
    affected_generation = create_queue(&queues, 31u);
    survivor_generation = create_queue(&queues, 32u);
    affected = prepare_submission(
        &queues, &owners, 31u, affected_generation, compute, true);
    later = prepare_submission(
        &queues, &owners, 31u, affected_generation, compute, true);
    survivor = prepare_submission(
        &queues, &owners, 32u, survivor_generation, render, true);
    slot = affected.reservation.event_slot[2];
    value = affected.reservation.target_stamp[2];
    event_terminal(
        &event, NTASI_AGX_EVENT_CHANNEL_ERROR, 1u,
        NTASI_AGX_PIPE_COMPUTE, slot, value);

    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.action_count == 1u &&
              transaction.actions[0].token == affected.reservation.token &&
              transaction.channel_queue_id == 31u &&
              transaction.channel_event_slot == slot &&
              transaction.channel_pipe_type == NTASI_AGX_PIPE_COMPUTE &&
              transaction.channel_event_value == value &&
              transaction.channel_observed_stamp == value - 0x100u &&
              transaction.fault_queue[30] == NTASI_AGX_QUEUE_FAULT_NONE &&
              transaction.fault_queue[31] == NTASI_AGX_QUEUE_FAULT_NONE,
          "ChannelError binds exact slot/pipe/value range");
    check(ntasi_agx_event_completion_apply(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              owners.records[affected.owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_TERMINAL &&
              !queues.queues[30].faulted &&
              owners.records[later.owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_ARMED &&
              owners.records[survivor.owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_ARMED,
          "ChannelError fails the range without poisoning the queue");
    check(queues.slots[slot].last_stamp == value,
          "ChannelError advances the reuse baseline through the failed value");
    check(ntasi_agx_queue_prepare(
              &queues, 31u, probe_reservation, probe_reservation,
              NULL, 0, &probe) == NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_abort(&queues, probe.token) ==
                  NTASI_AGX_QUEUE_OK,
          "ChannelError leaves later submissions reusable on the owner queue");

    event_terminal(
        &event, NTASI_AGX_EVENT_CHANNEL_ERROR, 1u,
        NTASI_AGX_PIPE_COMPUTE, slot, value);
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              transaction.action_count == 0u &&
              ntasi_agx_event_completion_apply(
                  &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK,
          "stale duplicate ChannelError cannot replay failure");

    slot = survivor.reservation.event_slot[1];
    value = survivor.reservation.target_stamp[1];
    event_terminal(
        &event, NTASI_AGX_EVENT_CHANNEL_ERROR, 0u,
        NTASI_AGX_PIPE_COMPUTE, slot, value);
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER,
          "ChannelError pipe/slot mismatch fails closed atomically");
    event_terminal(
        &event, NTASI_AGX_EVENT_CHANNEL_ERROR, 0u,
        NTASI_AGX_PIPE_FRAGMENT, slot, ntasi_agx_stamp_next(value));
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER,
          "ChannelError beyond submitted value fails closed atomically");
    event_terminal(
        &event, NTASI_AGX_EVENT_CHANNEL_ERROR, 0u,
        NTASI_AGX_PIPE_FRAGMENT, slot, value);
    event.result.channel_event_value--;
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER,
          "ChannelError decoded/result payload drift is tamper");
}

static void test_abort_and_source_tamper(void)
{
    struct ntasi_agx_queue_store queues;
    struct ntasi_agx_submission_owner_store owners;
    struct ntasi_agx_event_completion_transaction transaction;
    struct ntasi_agx_event_drain_transaction event;
    uint8_t slot = 10u;
    uint32_t stamp = UINT32_C(0x0a000100);

    init_stores(&queues, &owners);
    event_flag(&event, &slot, &stamp, 1u);
    event.result.fired_slot[0] = 11u;
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER,
          "decoded Flag bitmap mismatch rejects");
    event.result.fired_slot[0] = 10u;
    check(ntasi_agx_event_completion_prepare(
              &event, &queues, &owners, &transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK &&
              ntasi_agx_event_completion_abort(&transaction) ==
                  NTASI_AGX_EVENT_COMPLETION_OK,
          "stale-only prepared intake remains abortable");
    check(ntasi_agx_event_completion_abort(&transaction) ==
              NTASI_AGX_EVENT_COMPLETION_ERR_STATE,
          "aborted intake cannot abort twice");
}

int main(void)
{
    test_flag_success_owner_retirement();
    test_duplicate_stale_and_multislot_progress();
    test_invalid_stamp_faults_matching_queue();
    test_owner_tamper_and_grow_is_not_completion();
    test_fault_fails_all_live_queues_exactly_once();
    test_timeout_distinguishes_culprit_and_killed_queues();
    test_terminal_event_cannot_revoke_host_prepared_work();
    test_channel_error_targets_slot_pipe_and_value();
    test_abort_and_source_tamper();
    printf("agx-event-completion: owner-bound intake passed\n");
    return 0;
}
