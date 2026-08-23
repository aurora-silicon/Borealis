/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_time.h"
#include "agxkmd_t6020_params.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned checks;

static void check(int condition, const char *message)
{
    checks++;
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        _Exit(1);
    }
}

int main(void)
{
    const struct agxkmd_t6020_id_registers registers = {
        .id_version = (6u << 24) | (3u << 16) | (0x21u << 8),
        .id_counts_1 = 10u | (2u << 8) | (1u << 16),
        .id_counts_2 = 4u << 16,
        .core_masks_g14x = {0x7ffffu, 0u, 0u},
    };
    struct ntasi_kmd_uapi_params_global params;
    uint64_t nanoseconds = 0;

    check(agxkmd_t6020_params_measured(
              &registers, 1398000u, false, &params) ==
              AGXKMD_T6020_ID_OK,
          "live J414s register model produces GET_PARAMS");
    check(params.gpu_generation == 14u && params.gpu_variant == 'S' &&
              params.gpu_revision == 0x21u,
          "GET_PARAMS identifies measured G14S revision");
    check(params.num_clusters_total == 2u &&
              params.num_cores_per_cluster == 10u,
          "GET_PARAMS exposes complete two-cluster topology");
    check(params.core_masks[0] == 0x3ffu &&
              params.core_masks[1] == 0x1ffu,
          "GET_PARAMS exposes all nineteen active cores");
    check(params.max_frequency_khz == 1398000u,
          "GET_PARAMS uses Mu's J414s maximum frequency");
    check(params.vm_start == 0x4000u && params.vm_end == 0x7fffff8000ull,
          "GET_PARAMS preserves the shared user VA contract");
    check(ntasi_agx_t6020_ticks_to_ns(24000000u, &nanoseconds) ==
              NTASI_AGX_TIME_OK &&
              nanoseconds == 1000000000u,
          "GET_TIME converts one T6020 counter second exactly");

    printf("agxw-properties: OK (%u checks)\n", checks);
    return 0;
}
