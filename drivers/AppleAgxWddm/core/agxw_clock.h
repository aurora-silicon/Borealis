/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_CLOCK_H
#define AGXW_CLOCK_H

#include <stdint.h>

/* AGX command timestamps are published to userspace in nanoseconds.  Linux
 * Asahi consequently advertises a 1-GHz command timestamp domain even though
 * the underlying T6020 architectural physical counter runs at 24 MHz. */
#define AGXW_GPU_TIMESTAMP_FREQUENCY_HZ UINT64_C(1000000000)

enum agxw_clock_status {
    AGXW_CLOCK_OK = 0,
    AGXW_CLOCK_ERR_ARGUMENT = -1,
    AGXW_CLOCK_ERR_TOPOLOGY = -2,
    AGXW_CLOCK_ERR_FREQUENCY = -3,
    AGXW_CLOCK_ERR_CPU_COUNTER = -4,
    AGXW_CLOCK_ERR_OVERFLOW = -5,
};

struct agxw_clock_calibration {
    uint64_t gpu_frequency_hz;
    uint64_t gpu_clock_counter;
    uint64_t cpu_clock_counter;
};

/* Build one WDDM clock-calibration sample from platform-owned counter reads.
 *
 * The platform brackets one CNTPCT_EL0 read with two QPC reads.  The portable
 * core converts the physical counter into the same nanosecond domain as AGX
 * command timestamps and associates it with the overflow-safe QPC midpoint.
 * Output is committed only on success.
 */
int agxw_clock_calibrate_t6020(
    uint32_t node_ordinal,
    uint32_t engine_ordinal,
    uint64_t architectural_frequency_hz,
    uint64_t architectural_counter,
    uint64_t qpc_before,
    uint64_t qpc_after,
    struct agxw_clock_calibration *calibration);

#endif /* AGXW_CLOCK_H */
