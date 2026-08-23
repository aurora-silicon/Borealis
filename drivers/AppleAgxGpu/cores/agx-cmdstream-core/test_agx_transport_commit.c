/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_transport_commit.h"
#include "../../../AppleRtkit/AppleAscCore.h"
#include "../../../AppleRtkit/AppleRtkitRuntimeCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct send_log {
    uint8_t endpoints[3];
    uint64_t messages[3];
    uint32_t count;
    uint32_t fail_call;
    enum ntasi_agx_transport_send_result failure;
};

struct asc_send_result {
    int result;
};

struct operation_log {
    int32_t pending;
    uint32_t update_count;
    uint32_t send_count;
    uint32_t fail_update_call;
    enum ntasi_agx_transport_send_result send_result;
};

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static enum ntasi_agx_transport_send_result send_message(
    void *context, uint8_t endpoint, uint64_t message)
{
    struct send_log *log = context;

    check(log->count < 3u, "send log capacity");
    log->endpoints[log->count] = endpoint;
    log->messages[log->count] = message;
    log->count++;
    if (log->fail_call == log->count)
        return log->failure;
    return NTASI_AGX_TRANSPORT_SEND_ACCEPTED;
}

static enum ntasi_agx_transport_send_result send_apple_asc_result(
    void *context, uint8_t endpoint, uint64_t message)
{
    const struct asc_send_result *result = context;

    check(endpoint == NTASI_AGX_EP_DOORBELL && message != 0,
          "ASC classifier callback receives exact doorbell");
    return ntasi_agx_transport_classify_apple_asc_send_result(result->result);
}

static int operation_update_pending(void *context, int32_t delta)
{
    struct operation_log *log = context;

    log->update_count++;
    if (log->fail_update_call == log->update_count)
        return -1;
    if ((delta != 1 && delta != -1) || log->pending + delta < 0)
        return -1;
    log->pending += delta;
    return 0;
}

static enum ntasi_agx_transport_send_result operation_send(
    void *context, uint8_t endpoint, uint64_t message)
{
    struct operation_log *log = context;

    check(endpoint == NTASI_AGX_EP_DOORBELL &&
              message == ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_KICKFW),
          "operation sends exact KickFW doorbell");
    log->send_count++;
    return log->send_result;
}

static struct ntasi_agx_transport_identity identity(uint8_t pipe_mask,
                                                     uint8_t priority)
{
    struct ntasi_agx_transport_identity value;

    memset(&value, 0, sizeof(value));
    value.token = UINT64_C(0x123456789abcdef0);
    value.queue_id = 9u;
    value.queue_generation = 4u;
    value.pipe_mask = pipe_mask;
    value.priority = priority;
    return value;
}

static uint32_t active_count(uint8_t mask)
{
    uint32_t count = 0;

    while (mask != 0) {
        count += mask & 1u;
        mask >>= 1;
    }
    return count;
}

static uint8_t successful_prefix(uint8_t mask, uint32_t count)
{
    static const uint8_t order[3] = {
        NTASI_AGX_PIPE_FRAGMENT,
        NTASI_AGX_PIPE_VERTEX,
        NTASI_AGX_PIPE_COMPUTE,
    };
    uint8_t prefix = 0;
    uint32_t cursor;

    for (cursor = 0; cursor < 3u && count != 0; cursor++) {
        uint32_t pipe = order[cursor];
        uint8_t bit = (uint8_t)(1u << pipe);

        if ((mask & bit) == 0)
            continue;
        prefix |= bit;
        count--;
    }
    return prefix;
}

static void test_prepare_validation_and_atomicity(void)
{
    struct ntasi_agx_transport_transaction original;
    struct ntasi_agx_transport_transaction transaction;
    struct ntasi_agx_transport_identity value = identity(1u, 0u);

    memset(&original, 0xa5, sizeof(original));
    transaction = original;
    check(ntasi_agx_transport_prepare(NULL, &transaction) ==
              NTASI_AGX_TRANSPORT_ERR_ARGUMENT &&
              memcmp(&transaction, &original, sizeof(original)) == 0,
          "NULL identity fails without changing output");
    check(ntasi_agx_transport_prepare(&value, NULL) ==
              NTASI_AGX_TRANSPORT_ERR_ARGUMENT,
          "NULL transaction rejected");

#define CHECK_BAD(field, bad, label)                                            \
    do {                                                                        \
        struct ntasi_agx_transport_identity invalid = value;                    \
        transaction = original;                                                 \
        invalid.field = (bad);                                                  \
        check(ntasi_agx_transport_prepare(&invalid, &transaction) ==             \
                  NTASI_AGX_TRANSPORT_ERR_ARGUMENT &&                            \
                  memcmp(&transaction, &original, sizeof(original)) == 0, label);\
    } while (0)

    CHECK_BAD(token, 0, "zero token rejected atomically");
    CHECK_BAD(queue_id, 0, "zero queue id rejected atomically");
    CHECK_BAD(queue_generation, 0, "zero generation rejected atomically");
    CHECK_BAD(pipe_mask, 0, "empty pipe mask rejected atomically");
    CHECK_BAD(pipe_mask, 8, "unknown pipe bit rejected atomically");
    CHECK_BAD(priority, 4, "unknown priority rejected atomically");
#undef CHECK_BAD
}

static void test_direct_apple_asc_result_classification(void)
{
    struct ntasi_agx_transport_identity value = identity(1u, 0u);
    struct ntasi_agx_transport_transaction transaction;
    struct asc_send_result raw = {NTASI_RTKIT_RUNTIME_ERR_TRANSPORT};
    struct ntasi_agx_transport_platform platform = {
        &raw, send_apple_asc_result};

    check(ntasi_agx_transport_classify_apple_asc_send_result(NTASI_ASC_OK) ==
                  NTASI_AGX_TRANSPORT_SEND_ACCEPTED,
          "direct AppleAscCore success is accepted");
    check(ntasi_agx_transport_classify_apple_asc_send_result(
              NTASI_ASC_ERR_SEND_TIMEOUT) ==
                  NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT,
          "only direct AppleAscCore pre-write timeout is provably not sent");
    check(ntasi_agx_transport_classify_apple_asc_send_result(
              NTASI_ASC_ERR_ARGUMENT) == NTASI_AGX_TRANSPORT_SEND_UNKNOWN &&
              ntasi_agx_transport_classify_apple_asc_send_result(
                  NTASI_ASC_NO_MESSAGE) == NTASI_AGX_TRANSPORT_SEND_UNKNOWN &&
              ntasi_agx_transport_classify_apple_asc_send_result(
                  NTASI_RTKIT_RUNTIME_ERR_TRANSPORT) ==
                  NTASI_AGX_TRANSPORT_SEND_UNKNOWN &&
              ntasi_agx_transport_classify_apple_asc_send_result(-999) ==
                  NTASI_AGX_TRANSPORT_SEND_UNKNOWN,
          "argument, receive, generic RTKit, and unknown errors remain unknown");

    check(ntasi_agx_transport_prepare(&value, &transaction) ==
                  NTASI_AGX_TRANSPORT_OK &&
              !ntasi_agx_transport_is_irreversible(&value, &transaction) &&
              ntasi_agx_transport_commit(&value, &platform, &transaction) ==
                  NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE &&
              transaction.uncertain_pipe_mask == 1u &&
              ntasi_agx_transport_is_irreversible(&value, &transaction),
          "generic RTKit transport error cannot authorize rollback");

    raw.result = NTASI_ASC_ERR_SEND_TIMEOUT;
    check(ntasi_agx_transport_prepare(&value, &transaction) ==
                  NTASI_AGX_TRANSPORT_OK &&
              ntasi_agx_transport_commit(&value, &platform, &transaction) ==
                  NTASI_AGX_TRANSPORT_ERR_PLATFORM &&
              ntasi_agx_transport_can_rollback(&value, &transaction) &&
              !ntasi_agx_transport_is_irreversible(&value, &transaction),
          "direct pre-write timeout alone preserves rollback eligibility");

    raw.result = NTASI_ASC_OK;
    check(ntasi_agx_transport_prepare(&value, &transaction) ==
                  NTASI_AGX_TRANSPORT_OK &&
              ntasi_agx_transport_commit(&value, &platform, &transaction) ==
                  NTASI_AGX_TRANSPORT_OK &&
              ntasi_agx_transport_is_irreversible(&value, &transaction),
          "accepted direct ASC send is irreversible");
    transaction.identity_seal++;
    check(!ntasi_agx_transport_is_irreversible(&value, &transaction),
          "stale transport transaction cannot prove irreversibility");
    transaction.identity_seal--;
    transaction.state = NTASI_AGX_TRANSPORT_FAILED;
    check(!ntasi_agx_transport_is_irreversible(&value, &transaction),
          "forged failed state after a complete send is not irreversible proof");

    value = identity(5u, 0u);
    check(ntasi_agx_transport_prepare(&value, &transaction) ==
              NTASI_AGX_TRANSPORT_OK,
          "prepare non-prefix corruption fixture");
    transaction.state = NTASI_AGX_TRANSPORT_FAILED;
    transaction.sent_pipe_mask = 4u;
    transaction.uncertain_pipe_mask = 1u;
    check(!ntasi_agx_transport_is_irreversible(&value, &transaction),
          "non-prefix accepted mask cannot prove irreversible ordering");
}

static void test_all_masks_priorities_and_exact_order(void)
{
    static const uint8_t order[3] = {
        NTASI_AGX_PIPE_FRAGMENT,
        NTASI_AGX_PIPE_VERTEX,
        NTASI_AGX_PIPE_COMPUTE,
    };
    uint32_t priority;
    uint32_t mask;

    for (priority = 0; priority < 4u; priority++) {
        for (mask = 1; mask <= NTASI_AGX_TRANSPORT_PIPE_MASK; mask++) {
            struct ntasi_agx_transport_transaction transaction;
            struct ntasi_agx_transport_identity value =
                identity((uint8_t)mask, (uint8_t)priority);
            struct send_log log = {0};
            struct ntasi_agx_transport_platform platform = {
                &log, send_message};
            uint32_t expected_index = 0;
            uint32_t pipe;

            check(ntasi_agx_transport_prepare(&value, &transaction) ==
                      NTASI_AGX_TRANSPORT_OK,
                  "prepare all pipe-mask/priority combinations");
            for (pipe = 0; pipe < 3u; pipe++) {
                uint64_t expected = 0;

                if ((mask & (1u << pipe)) != 0)
                    expected = ntasi_agx_msg_doorbell(
                        ntasi_agx_doorbell_pipe((uint8_t)pipe,
                                                (uint8_t)priority));
                check(transaction.messages[pipe] == expected,
                      "prepare stores exact active messages and zero inactive slots");
            }
            check(ntasi_agx_transport_commit(&value, &platform, &transaction) ==
                      NTASI_AGX_TRANSPORT_OK,
                  "commit all active pipes");
            check(log.count == active_count((uint8_t)mask) &&
                      transaction.sent_pipe_mask == mask &&
                      transaction.uncertain_pipe_mask == 0 &&
                      transaction.state == NTASI_AGX_TRANSPORT_COMMITTED,
                  "success records exact full sent mask and committed state");
            for (pipe = 0; pipe < 3u; pipe++) {
                uint32_t ordered_pipe = order[pipe];

                if ((mask & (1u << ordered_pipe)) == 0)
                    continue;
                check(log.endpoints[expected_index] == NTASI_AGX_EP_DOORBELL &&
                          log.messages[expected_index] ==
                              ntasi_agx_msg_doorbell(ntasi_agx_doorbell_pipe(
                                  (uint8_t)ordered_pipe, (uint8_t)priority)),
                      "transport sends endpoint 0x21 in Asahi F/V/C order");
                expected_index++;
            }
            check(!ntasi_agx_transport_can_rollback(&value, &transaction) &&
                      ntasi_agx_transport_abort(&value, &transaction) ==
                          NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE &&
                      ntasi_agx_transport_commit(&value, &platform,
                                                 &transaction) ==
                          NTASI_AGX_TRANSPORT_ERR_STATE,
                  "committed transport cannot roll back, abort, or commit twice");
        }
    }
}

static void test_every_failure_index(void)
{
    uint32_t mask;

    for (mask = 1; mask <= NTASI_AGX_TRANSPORT_PIPE_MASK; mask++) {
        uint32_t fail_call;
        uint32_t sends = active_count((uint8_t)mask);

        for (fail_call = 1; fail_call <= sends; fail_call++) {
            struct ntasi_agx_transport_transaction transaction;
            struct ntasi_agx_transport_identity value =
                identity((uint8_t)mask, 3u);
            struct send_log log = {0};
            struct ntasi_agx_transport_platform platform = {
                &log, send_message};
            uint8_t expected_sent =
                successful_prefix((uint8_t)mask, fail_call - 1u);
            log.fail_call = fail_call;
            log.failure = NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT;
            check(ntasi_agx_transport_prepare(&value, &transaction) ==
                      NTASI_AGX_TRANSPORT_OK &&
                      ntasi_agx_transport_commit(&value, &platform,
                                                 &transaction) ==
                          NTASI_AGX_TRANSPORT_ERR_PLATFORM,
                  "inject every transport failure index");
            check(log.count == fail_call &&
                      transaction.sent_pipe_mask == expected_sent,
                  "failure records each successful callback immediately");
            check(transaction.uncertain_pipe_mask == 0,
                  "provably-not-sent failure records no uncertainty");
            check(transaction.state == NTASI_AGX_TRANSPORT_PREPARED,
                  "mailbox full retains a resumable prepared transaction");
            if (fail_call == 1u) {
                check(ntasi_agx_transport_can_rollback(&value,
                                                        &transaction) &&
                          !ntasi_agx_transport_is_irreversible(
                              &value, &transaction),
                      "zero-success failure remains rollback eligible");
            } else {
                check(!ntasi_agx_transport_can_rollback(&value,
                                                         &transaction) &&
                          ntasi_agx_transport_is_irreversible(
                              &value, &transaction) &&
                          ntasi_agx_transport_abort(&value, &transaction) ==
                              NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE,
                      "accepted prefix is irreversible while retryable");
            }
            memset(&log, 0, sizeof(log));
            check(ntasi_agx_transport_commit(&value, &platform,
                                             &transaction) ==
                      NTASI_AGX_TRANSPORT_OK &&
                      transaction.sent_pipe_mask == mask &&
                      log.count == sends - (fail_call - 1u),
                  "retry skips the accepted prefix and reaches completion");
            if (fail_call == 1u) {
                check(!ntasi_agx_transport_can_rollback(&value,
                                                         &transaction),
                      "completed retry is no longer rollback eligible");
            }
        }
    }
}

static void test_every_unknown_index(void)
{
    uint32_t mask;

    for (mask = 1; mask <= NTASI_AGX_TRANSPORT_PIPE_MASK; mask++) {
        uint32_t fail_call;
        uint32_t sends = active_count((uint8_t)mask);

        for (fail_call = 1; fail_call <= sends; fail_call++) {
            struct ntasi_agx_transport_transaction transaction;
            struct ntasi_agx_transport_identity value =
                identity((uint8_t)mask, 1u);
            struct send_log log = {0};
            struct ntasi_agx_transport_platform platform = {
                &log, send_message};
            uint8_t expected_sent =
                successful_prefix((uint8_t)mask, fail_call - 1u);
            uint8_t uncertain =
                (uint8_t)(successful_prefix((uint8_t)mask, fail_call) ^
                          expected_sent);

            log.fail_call = fail_call;
            log.failure = NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
            check(ntasi_agx_transport_prepare(&value, &transaction) ==
                      NTASI_AGX_TRANSPORT_OK &&
                      ntasi_agx_transport_commit(&value, &platform,
                                                 &transaction) ==
                          NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE &&
                      transaction.state == NTASI_AGX_TRANSPORT_FAILED &&
                      transaction.sent_pipe_mask == expected_sent &&
                      transaction.uncertain_pipe_mask == uncertain &&
                      !ntasi_agx_transport_can_rollback(&value,
                                                        &transaction) &&
                      ntasi_agx_transport_abort(&value, &transaction) ==
                          NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE &&
                      ntasi_agx_transport_commit(&value, &platform,
                                                 &transaction) ==
                          NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE,
                  "unknown result at every index is irreversibly fail-closed");
        }
    }

    {
        struct ntasi_agx_transport_transaction transaction;
        struct ntasi_agx_transport_identity value = identity(1u, 0u);
        struct send_log log = {0};
        struct ntasi_agx_transport_platform platform = {
            &log, send_message};

        log.fail_call = 1u;
        log.failure = (enum ntasi_agx_transport_send_result)99;
        check(ntasi_agx_transport_prepare(&value, &transaction) ==
                  NTASI_AGX_TRANSPORT_OK &&
                  ntasi_agx_transport_commit(&value, &platform,
                                             &transaction) ==
                      NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE &&
                  transaction.uncertain_pipe_mask == 1u &&
                  transaction.state == NTASI_AGX_TRANSPORT_FAILED,
              "out-of-contract callback result is unknown and irreversible");
    }
}

static void test_abort_and_strict_validation(void)
{
    struct ntasi_agx_transport_identity value = identity(5u, 2u);
    struct ntasi_agx_transport_transaction transaction;
    struct ntasi_agx_transport_transaction changed;
    struct ntasi_agx_transport_platform platform = {0};
    struct send_log log = {0};

    platform.context = &log;
    platform.send = send_message;
    check(ntasi_agx_transport_prepare(&value, &transaction) ==
              NTASI_AGX_TRANSPORT_OK &&
              ntasi_agx_transport_can_rollback(&value, &transaction) &&
              ntasi_agx_transport_abort(&value, &transaction) ==
                  NTASI_AGX_TRANSPORT_OK &&
              transaction.state == NTASI_AGX_TRANSPORT_ABORTED &&
              !ntasi_agx_transport_can_rollback(&value, &transaction) &&
              ntasi_agx_transport_abort(&value, &transaction) ==
                  NTASI_AGX_TRANSPORT_ERR_STATE,
          "abort consumes an untouched prepared transaction");

    check(ntasi_agx_transport_prepare(&value, &transaction) ==
              NTASI_AGX_TRANSPORT_OK,
          "prepare provably-not-sent abort fixture");
    log.fail_call = 1u;
    log.failure = NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT;
    check(ntasi_agx_transport_commit(&value, &platform, &transaction) ==
              NTASI_AGX_TRANSPORT_ERR_PLATFORM &&
              ntasi_agx_transport_can_rollback(&value, &transaction) &&
              ntasi_agx_transport_abort(&value, &transaction) ==
                  NTASI_AGX_TRANSPORT_OK,
          "provably-not-sent first callback may roll back then abort");
    memset(&log, 0, sizeof(log));

    check(ntasi_agx_transport_prepare(&value, &transaction) ==
              NTASI_AGX_TRANSPORT_OK,
          "reprepare strict validation fixture");
    changed = transaction;
    changed.identity.queue_id++;
    check(ntasi_agx_transport_commit(&value, &platform, &changed) ==
              NTASI_AGX_TRANSPORT_ERR_STALE && log.count == 0,
          "mutated stored identity rejected before send");
    changed = transaction;
    changed.identity_seal++;
    check(ntasi_agx_transport_commit(&value, &platform, &changed) ==
              NTASI_AGX_TRANSPORT_ERR_STALE && log.count == 0,
          "mutated identity seal rejected before send");
    changed = transaction;
    changed.messages[0] ^= 1u;
    check(ntasi_agx_transport_commit(&value, &platform, &changed) ==
              NTASI_AGX_TRANSPORT_ERR_STALE && log.count == 0,
          "mutated active message rejected before send");
    changed = transaction;
    changed.messages[1] = UINT64_C(0x8300000000000001);
    check(ntasi_agx_transport_commit(&value, &platform, &changed) ==
              NTASI_AGX_TRANSPORT_ERR_STALE && log.count == 0,
          "nonzero inactive message rejected before send");
    changed = transaction;
    changed.sent_pipe_mask = 2u;
    check(ntasi_agx_transport_commit(&value, &platform, &changed) ==
              NTASI_AGX_TRANSPORT_ERR_STALE && log.count == 0,
          "sent bit outside active mask rejected before send");
    changed = transaction;
    changed.uncertain_pipe_mask = 2u;
    check(ntasi_agx_transport_commit(&value, &platform, &changed) ==
              NTASI_AGX_TRANSPORT_ERR_STALE && log.count == 0,
          "uncertainty bit outside active mask rejected before send");
    changed = transaction;
    changed.sent_pipe_mask = 1u;
    changed.uncertain_pipe_mask = 1u;
    check(ntasi_agx_transport_commit(&value, &platform, &changed) ==
              NTASI_AGX_TRANSPORT_ERR_STALE && log.count == 0,
          "accepted and uncertain masks cannot overlap");
    changed = transaction;
    value.queue_generation++;
    check(ntasi_agx_transport_commit(&value, &platform, &changed) ==
              NTASI_AGX_TRANSPORT_ERR_STALE && log.count == 0,
          "caller identity drift rejected before send");
    check(ntasi_agx_transport_commit(NULL, &platform, &changed) ==
              NTASI_AGX_TRANSPORT_ERR_ARGUMENT &&
              ntasi_agx_transport_commit(&changed.identity, NULL, &changed) ==
                  NTASI_AGX_TRANSPORT_ERR_ARGUMENT,
          "commit rejects missing identity and platform");
    platform.send = NULL;
    check(ntasi_agx_transport_commit(&changed.identity, &platform, &changed) ==
              NTASI_AGX_TRANSPORT_ERR_ARGUMENT,
          "commit rejects missing send callback");
}

static void test_operation_lifetime_and_failures(void)
{
    const uint64_t token = UINT64_C(0x123456789abcdef0);
    struct ntasi_agx_operation_transaction transaction;
    struct ntasi_agx_operation_transaction original;
    struct operation_log log = {0};
    struct ntasi_agx_operation_platform platform = {
        &log, operation_update_pending, operation_send};

    memset(&original, 0xa5, sizeof(original));
    transaction = original;
    check(ntasi_agx_operation_prepare(0, &transaction) ==
              NTASI_AGX_TRANSPORT_ERR_ARGUMENT &&
              memcmp(&transaction, &original, sizeof(original)) == 0,
          "zero-token operation prepare is atomic");
    check(ntasi_agx_operation_prepare(token, &transaction) ==
              NTASI_AGX_TRANSPORT_OK &&
              !ntasi_agx_operation_has_ownership(token, &transaction),
          "prepare operation without taking counter ownership");
    log.send_result = NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT;
    check(ntasi_agx_operation_commit(token, &platform, &transaction) ==
              NTASI_AGX_TRANSPORT_ERR_PLATFORM &&
              transaction.state == NTASI_AGX_OPERATION_OWNED &&
              log.pending == 1 && log.update_count == 1 &&
              log.send_count == 1 &&
              ntasi_agx_operation_has_ownership(token, &transaction),
          "pre-write KickFW timeout retains one counter owner");
    log.send_result = NTASI_AGX_TRANSPORT_SEND_ACCEPTED;
    check(ntasi_agx_operation_commit(token, &platform, &transaction) ==
              NTASI_AGX_TRANSPORT_OK &&
              transaction.state == NTASI_AGX_OPERATION_KICKED &&
              log.pending == 1 && log.update_count == 1 &&
              log.send_count == 2,
          "KickFW retry never increments pending twice");
    check(ntasi_agx_operation_commit(token, &platform, &transaction) ==
              NTASI_AGX_TRANSPORT_ERR_STATE &&
              log.send_count == 2 && log.update_count == 1,
          "accepted KickFW cannot be sent twice");
    check(ntasi_agx_operation_release(token, &platform, &transaction) ==
              NTASI_AGX_TRANSPORT_OK &&
              log.pending == 0 && log.update_count == 2 &&
              ntasi_agx_operation_is_released(token, &transaction) &&
              ntasi_agx_operation_release(token, &platform, &transaction) ==
                  NTASI_AGX_TRANSPORT_ERR_STATE &&
              log.update_count == 2,
          "terminal release decrements exactly once");

    memset(&log, 0, sizeof(log));
    log.fail_update_call = 1;
    log.send_result = NTASI_AGX_TRANSPORT_SEND_ACCEPTED;
    check(ntasi_agx_operation_prepare(token, &transaction) ==
              NTASI_AGX_TRANSPORT_OK &&
              ntasi_agx_operation_commit(token, &platform, &transaction) ==
                  NTASI_AGX_TRANSPORT_ERR_PLATFORM &&
              transaction.state == NTASI_AGX_OPERATION_PREPARED &&
              log.pending == 0 && log.send_count == 0,
          "failed increment leaves the operation fully prepared");
    log.fail_update_call = 0;
    log.send_result = NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
    check(ntasi_agx_operation_commit(token, &platform, &transaction) ==
              NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE &&
              transaction.state == NTASI_AGX_OPERATION_FAILED &&
              log.pending == 1 && log.send_count == 1 &&
              ntasi_agx_operation_has_ownership(token, &transaction),
          "unknown KickFW result retains counter ownership fail-closed");
    log.fail_update_call = log.update_count + 1u;
    check(ntasi_agx_operation_release(token, &platform, &transaction) ==
              NTASI_AGX_TRANSPORT_ERR_PLATFORM &&
              transaction.state == NTASI_AGX_OPERATION_FAILED &&
              log.pending == 1,
          "failed decrement retains exact release cursor");
    log.fail_update_call = 0;
    check(ntasi_agx_operation_release(token, &platform, &transaction) ==
              NTASI_AGX_TRANSPORT_OK && log.pending == 0,
          "decrement retry releases unknown KickFW owner once");

    memset(&log, 0, sizeof(log));
    check(ntasi_agx_operation_prepare(token, &transaction) ==
              NTASI_AGX_TRANSPORT_OK &&
              ntasi_agx_operation_release(token, &platform, &transaction) ==
                  NTASI_AGX_TRANSPORT_OK &&
              transaction.state == NTASI_AGX_OPERATION_ABORTED &&
              log.update_count == 0 && log.pending == 0,
          "pre-acquire completion abort needs no decrement");
    check(!ntasi_agx_operation_has_ownership(token + 1u, &transaction) &&
              !ntasi_agx_operation_is_released(token + 1u, &transaction),
          "stale operation token proves neither ownership nor release");
}

int main(void)
{
    test_prepare_validation_and_atomicity();
    test_direct_apple_asc_result_classification();
    test_all_masks_priorities_and_exact_order();
    test_every_failure_index();
    test_every_unknown_index();
    test_abort_and_strict_validation();
    test_operation_lifetime_and_failures();
    puts("agx transport commit tests: OK");
    return 0;
}
