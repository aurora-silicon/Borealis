/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayStartTelemetry.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-display-start-telemetry: FAIL: %s\n", what);
        exit(1);
    }
}

int main(void)
{
    check(sizeof(struct apple_display_start_telemetry_v1) == 168u,
          "fixed record size");
    check(offsetof(struct apple_display_start_telemetry_v1, terminal_status) ==
              24u,
          "status block offset");
    check(offsetof(struct apple_display_start_telemetry_v1, physical_address) ==
              56u,
          "physical block offset");
    check(offsetof(struct apple_display_start_telemetry_v1, width) == 80u,
          "display information offset");
    check(APPLE_DISPLAY_START_STAGE_COMPLETE == 11,
          "append-only stage numbering");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcp_takeover_status) == 160u,
          "v3 takeover result appended after the v2 prefix");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcp_cleanup_status) == 164u,
          "v3 cleanup result follows takeover result");
    check(APPLE_DISPLAY_START_SOURCE_RETAINED_DART == 2,
          "source numbering");
    puts("apple-display-start-telemetry: fixed registry ABI passed");
    return 0;
}
