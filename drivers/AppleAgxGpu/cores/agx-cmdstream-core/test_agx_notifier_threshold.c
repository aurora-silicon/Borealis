/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * The three invariants that make the notifier-threshold fix safe.
 *
 * The threshold gates every firmware completion event. Raising it by the
 * wrong amount does not fail loudly -- it makes firmware go quiet, which is
 * indistinguishable from the bug the raise exists to fix and costs a hardware
 * round to tell apart. So the properties are asserted here rather than argued
 * in a comment:
 *
 *   1. it rises by exactly notification_count per submission,
 *   2. it is restored exactly on rollback,
 *   3. it is UNCHANGED across N retries of the same transaction.
 *
 * (3) is the one that matters most: the submission path re-enters its
 * transport commit on a full mailbox, so a raise that is not idempotent would
 * drift the threshold permanently ahead of the firmware-side count.
 */

#include "agx_notifier_threshold.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

int main(void)
{
    uint8_t threshold[NTASI_AGX_G14X_THRESHOLD_SIZE];
    struct ntasi_agx_notifier_threshold_txn txn;

    /* ---- 1. rises by exactly notification_count, and accumulates ---- */
    memset(threshold, 0, sizeof(threshold));
    check(ntasi_agx_notifier_threshold_read(threshold) == 0,
          "a fresh queue's threshold is zero -- the unfixed state");

    ntasi_agx_notifier_threshold_txn_init(&txn);
    check(ntasi_agx_notifier_threshold_raise(
              threshold, sizeof(threshold), 1u, &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_OK,
          "raise(1) succeeds");
    check(ntasi_agx_notifier_threshold_read(threshold) == 1,
          "one compute command raises the threshold by exactly 1");

    /* A second, independent submission accumulates on top. */
    ntasi_agx_notifier_threshold_txn_init(&txn);
    check(ntasi_agx_notifier_threshold_raise(
              threshold, sizeof(threshold), 2u, &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_OK,
          "raise(2) succeeds");
    check(ntasi_agx_notifier_threshold_read(threshold) == 3,
          "a render command (notification_count 2) accumulates to 3");

    /* ---- 2. restored exactly on rollback ---- */
    ntasi_agx_notifier_threshold_txn_init(&txn);
    check(ntasi_agx_notifier_threshold_raise(
              threshold, sizeof(threshold), 5u, &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_OK,
          "raise(5) succeeds");
    check(ntasi_agx_notifier_threshold_read(threshold) == 8,
          "threshold is 8 while the submission is staged");
    check(ntasi_agx_notifier_threshold_restore(
              threshold, sizeof(threshold), &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_OK,
          "restore succeeds");
    check(ntasi_agx_notifier_threshold_read(threshold) == 3,
          "rollback restores EXACTLY the pre-raise value, not zero");
    check(txn.raised == 0 && txn.amount == 0,
          "a restored transaction is no longer claimed");

    /* Restoring twice must not subtract twice. */
    check(ntasi_agx_notifier_threshold_restore(
              threshold, sizeof(threshold), &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_OK,
          "a second restore is a no-op, not an error");
    check(ntasi_agx_notifier_threshold_read(threshold) == 3,
          "a second restore does not subtract again");

    /* ---- 3. unchanged across N retries of one transaction ---- */
    /* This models the submission path's commit loop, which re-enters on a
     * full mailbox. Without the gate, the threshold would reach 3 + 4*7. */
    ntasi_agx_notifier_threshold_txn_init(&txn);
    for (unsigned retry = 0; retry < 64u; retry++) {
        check(ntasi_agx_notifier_threshold_raise(
                  threshold, sizeof(threshold), 4u, &txn) ==
                  NTASI_AGX_NOTIFIER_THRESHOLD_OK,
              "every retry of raise() reports success");
    }
    check(ntasi_agx_notifier_threshold_read(threshold) == 7,
          "64 retries of one transaction raise the threshold exactly ONCE");
    check(txn.amount == 4,
          "the transaction remembers what it added, not what it was asked");

    /* And a rollback after those retries still undoes exactly one increment. */
    check(ntasi_agx_notifier_threshold_restore(
              threshold, sizeof(threshold), &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_OK,
          "restore after retries succeeds");
    check(ntasi_agx_notifier_threshold_read(threshold) == 3,
          "rollback after 64 retries subtracts exactly one increment");

    /* ---- edges ---- */
    ntasi_agx_notifier_threshold_txn_init(&txn);
    check(ntasi_agx_notifier_threshold_raise(
              threshold, sizeof(threshold), 0u, &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_OK,
          "a zero count is legal");
    check(ntasi_agx_notifier_threshold_read(threshold) == 3,
          "a zero count changes nothing");
    check(txn.raised == 1,
          "a zero count still CLAIMS the transaction, so a later raise on the "
          "same txn cannot sneak an increment in");
    check(ntasi_agx_notifier_threshold_raise(
              threshold, sizeof(threshold), 9u, &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_OK &&
              ntasi_agx_notifier_threshold_read(threshold) == 3,
          "a claimed transaction ignores a later, different count");

    /* Argument refusals. */
    ntasi_agx_notifier_threshold_txn_init(&txn);
    check(ntasi_agx_notifier_threshold_raise(NULL, 8u, 1u, &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_ERR_ARGUMENT,
          "a null buffer is refused");
    check(ntasi_agx_notifier_threshold_raise(
              threshold, NTASI_AGX_G14X_THRESHOLD_SIZE - 1u, 1u, &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_ERR_ARGUMENT,
          "a short buffer is refused");
    check(ntasi_agx_notifier_threshold_raise(threshold, 8u, 1u, NULL) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_ERR_ARGUMENT,
          "a null transaction is refused");

    /* Overflow, and a restore whose amount is no longer justified. */
    {
        uint8_t max_buf[NTASI_AGX_G14X_THRESHOLD_SIZE];

        memset(max_buf, 0xff, sizeof(max_buf));
        ntasi_agx_notifier_threshold_txn_init(&txn);
        check(ntasi_agx_notifier_threshold_raise(
                  max_buf, sizeof(max_buf), 1u, &txn) ==
                  NTASI_AGX_NOTIFIER_THRESHOLD_ERR_STATE,
              "a raise that would wrap is refused, not wrapped");
        check(txn.raised == 0,
              "a refused raise does not claim the transaction");

        memset(max_buf, 0, sizeof(max_buf));
        ntasi_agx_notifier_threshold_txn_init(&txn);
        (void)ntasi_agx_notifier_threshold_raise(
            max_buf, sizeof(max_buf), 6u, &txn);
        memset(max_buf, 0, sizeof(max_buf)); /* somebody else moved it */
        check(ntasi_agx_notifier_threshold_restore(
                  max_buf, sizeof(max_buf), &txn) ==
                  NTASI_AGX_NOTIFIER_THRESHOLD_ERR_STATE,
              "a restore it can no longer justify is refused, not underflowed");
    }

    /* A rollback of a submission that failed before it ever resolved the
     * threshold mapping must be a clean no-op, not an argument error -- the
     * driver's rollback path runs unconditionally and has no way to know. */
    ntasi_agx_notifier_threshold_txn_init(&txn);
    check(ntasi_agx_notifier_threshold_restore(NULL, 0, &txn) ==
              NTASI_AGX_NOTIFIER_THRESHOLD_OK,
          "restoring a transaction that never raised, with no buffer "
          "resolved, is a no-op");

    if (failures) {
        printf("agx-notifier-threshold: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("agx-notifier-threshold: raise/restore exactly-once, retry "
           "idempotence, rollback symmetry and refusal paths passed\n");
    return 0;
}
