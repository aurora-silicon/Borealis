/* SPDX-License-Identifier: MIT */
#pragma once
#include "AppleCpuFreqCore.h"
/* OS-neutral transition engine. Hardware bindings supply monotonic time and
 * the firmware notification; Windows power policy stays outside this core. */
struct ntasi_cpufreq_transition_ops {
    uint64_t (*read_command)(void *);
    void (*write_command)(void *, uint64_t);
    uint64_t (*now_us)(void *);
    void (*pause)(void *);
    int (*publish_completed)(void *, uint32_t);
};
enum ntasi_cpufreq_transition_status {
    NTASI_CPUFREQ_TRANSITION_OK,
    NTASI_CPUFREQ_TRANSITION_ARGUMENT,
    NTASI_CPUFREQ_TRANSITION_RANGE,
    NTASI_CPUFREQ_TRANSITION_BUSY,
    NTASI_CPUFREQ_TRANSITION_TIMEOUT,
    NTASI_CPUFREQ_TRANSITION_READBACK,
    NTASI_CPUFREQ_TRANSITION_FIRMWARE
};
int ntasi_cpufreq_transition_apply(const struct ntasi_cpufreq_transition_ops *,
    void *, const struct ntasi_cpufreq_pstate_params *, uint32_t pstate,
    uint32_t first_pstate, uint32_t table_size, uint32_t timeout_us);
/* T6050 PMP CPU request codec: preserve the five firmware constraints and
 * publish the logical state (ACC index minus2) with VALID. */
int ntasi_cpufreq_t6050_pmp_encode(uint64_t previous, uint32_t pstate,
                                  uint64_t *value);
