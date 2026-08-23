/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agxw_tdr_policy.h"

#include <stdbool.h>
#include <stdio.h>

static unsigned checks;
static unsigned failures;

static void check(bool condition, const char *message)
{
    checks++;
    if (!condition) {
        failures++;
        fprintf(stderr, "FAIL: %s\n", message);
    }
}

int main(void)
{
    const uint32_t deferred = 13u;
    const uint32_t all_owners =
        AGXW_TDR_OWNER_MAILBOX_WORK |
        AGXW_TDR_OWNER_SUBMISSION_PUBLICATION |
        AGXW_TDR_OWNER_COMPLETION_NOTIFICATION |
        AGXW_TDR_OWNER_APPLICATION_COMPLETION |
        AGXW_TDR_OWNER_LEGACY_SCHEDULER |
        AGXW_TDR_OWNER_PREEMPT_NOTIFICATION |
        AGXW_TDR_OWNER_COMPLETION_POLL_WORK;

    check(agxw_tdr_reset_disposition_make(1u, 0u, 6u, deferred) ==
              AGXW_TDR_RESET_CONTINUE_READY,
          "successful halt/resume remains ready for Restart publication");
    check(agxw_tdr_reset_disposition_make(0u, 1u, deferred, deferred) ==
              AGXW_TDR_RESET_PHYSICAL_STOP,
          "owner-held busy reset still establishes physical no-DMA");
    check(agxw_tdr_reset_disposition_make(0u, 1u, 1u, deferred) ==
              AGXW_TDR_RESET_PHYSICAL_STOP,
          "unrelated busy status cannot bypass the no-DMA fallback");
    check(agxw_tdr_reset_disposition_make(0u, 0u, deferred, deferred) ==
              AGXW_TDR_RESET_PHYSICAL_STOP,
          "deferred stage without the exact busy status fails closed");
    check(agxw_tdr_reset_disposition_make(0u, 0u, 2u, deferred) ==
              AGXW_TDR_RESET_PHYSICAL_STOP,
          "firmware that never halts requires the proven ASC stop");
    check(agxw_tdr_restart_disposition_make(0u, 0u) ==
              AGXW_TDR_RESTART_RETRY_HALT,
          "Restart retries the halt boundary after owners unwind");
    check(agxw_tdr_restart_disposition_make(1u, 0u) ==
              AGXW_TDR_RESTART_PUBLISH_READY,
          "Restart does not repeat an already-published halt handshake");
    check(agxw_tdr_restart_disposition_make(0u, 1u) ==
              AGXW_TDR_RESTART_FAIL_STOPPED,
          "Restart fails closed after physical ASC stop");
    check(agxw_tdr_restart_disposition_make(1u, 1u) ==
              AGXW_TDR_RESTART_FAIL_STOPPED,
          "physical stop takes priority over stale halt/resume telemetry");
    check(agxw_tdr_transient_owner_mask_make(
              0u, 0u, 0u, 0u, 0u, 0u, 0u) == 0u,
          "an owner-free boundary has an empty mask");
    check(agxw_tdr_transient_owner_mask_make(
              1u, 2u, 3u, 4u, 5u, 6u, 7u) == all_owners,
          "every nonzero owner is represented in the drain mask");
    check(agxw_tdr_transient_owner_mask_make(
              1u, 0u, 0u, 0u, 0u, 0u, 0u) ==
              AGXW_TDR_OWNER_MAILBOX_WORK,
          "mailbox worker ownership cannot disappear from the mask");
    check(agxw_tdr_transient_owner_mask_make(
              0u, 0u, 1u, 0u, 0u, 0u, 0u) ==
              AGXW_TDR_OWNER_SUBMISSION_PUBLICATION,
          "submission publication ownership cannot disappear from the mask");
    check(agxw_tdr_transient_owner_mask_make(
              0u, 0u, 0u, 1u, 1u, 1u, 1u) ==
              (AGXW_TDR_OWNER_COMPLETION_NOTIFICATION |
               AGXW_TDR_OWNER_APPLICATION_COMPLETION |
               AGXW_TDR_OWNER_LEGACY_SCHEDULER |
               AGXW_TDR_OWNER_PREEMPT_NOTIFICATION),
          "all scheduler notification owners share the drain boundary");
    check(agxw_tdr_transient_owner_mask_make(
              0u, 1u, 0u, 0u, 0u, 0u, 0u) ==
              AGXW_TDR_OWNER_COMPLETION_POLL_WORK,
          "independent completion-poll worker cannot escape TDR drain proof");

    if (failures != 0u) {
        fprintf(stderr, "AgxwTdrPolicyTests: %u/%u failed\n",
                failures, checks);
        return 1;
    }
    printf("AgxwTdrPolicyTests: OK (%u checks)\n", checks);
    return 0;
}
