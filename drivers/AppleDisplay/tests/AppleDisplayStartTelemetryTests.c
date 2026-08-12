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
    check(APPLE_DISPLAY_START_TELEMETRY_VERSION == 4u,
          "v4 identity accompanies the appended dcpep fields");
    check(sizeof(struct apple_display_start_telemetry_v1) == 176u,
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
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcpep_ready) == 168u,
          "v4 dcpep readiness appended after the v3 prefix");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcpep_init_status) == 172u,
          "v4 dcpep terminal status follows readiness");
    check(APPLE_DISPLAY_START_SOURCE_RETAINED_DART == 2,
          "source numbering");
    puts("apple-display-start-telemetry: fixed registry ABI passed");
    return 0;
}
