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
    check(sizeof(struct apple_display_start_telemetry_v1) == 112u,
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
    check(APPLE_DISPLAY_START_SOURCE_RETAINED_DART == 2,
          "source numbering");
    puts("apple-display-start-telemetry: fixed registry ABI passed");
    return 0;
}
