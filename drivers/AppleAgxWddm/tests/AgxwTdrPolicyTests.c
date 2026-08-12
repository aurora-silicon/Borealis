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
              AGXW_TDR_RESTART_RETAINED_STOPPED,
          "Restart skips firmware-halt polling after physical ASC stop");
    check(agxw_tdr_restart_disposition_make(1u, 1u) ==
              AGXW_TDR_RESTART_PUBLISH_READY,
          "ready halt/resume proof takes priority over stale stop telemetry");

    if (failures != 0u) {
        fprintf(stderr, "AgxwTdrPolicyTests: %u/%u failed\n",
                failures, checks);
        return 1;
    }
    printf("AgxwTdrPolicyTests: OK (%u checks)\n", checks);
    return 0;
}
