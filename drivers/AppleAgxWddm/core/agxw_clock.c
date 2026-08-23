/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_clock.h"

#include <stddef.h>

#include "agx_time.h"

int agxw_clock_calibrate_t6020(
    uint32_t node_ordinal,
    uint32_t engine_ordinal,
    uint64_t architectural_frequency_hz,
    uint64_t architectural_counter,
    uint64_t qpc_before,
    uint64_t qpc_after,
    struct agxw_clock_calibration *calibration)
{
    struct agxw_clock_calibration next;

    if (calibration == NULL)
        return AGXW_CLOCK_ERR_ARGUMENT;
    if (node_ordinal != 0u || engine_ordinal != 0u)
        return AGXW_CLOCK_ERR_TOPOLOGY;
    if (architectural_frequency_hz != NTASI_AGX_T6020_COUNTER_HZ)
        return AGXW_CLOCK_ERR_FREQUENCY;
    if (qpc_after < qpc_before)
        return AGXW_CLOCK_ERR_CPU_COUNTER;

    next.gpu_frequency_hz = AGXW_GPU_TIMESTAMP_FREQUENCY_HZ;
    if (ntasi_agx_t6020_ticks_to_ns(
            architectural_counter, &next.gpu_clock_counter) !=
        NTASI_AGX_TIME_OK)
        return AGXW_CLOCK_ERR_OVERFLOW;

    /* qpc_before + qpc_after can overflow.  This form cannot because the
     * subtraction is ordered and the result remains within the endpoints. */
    next.cpu_clock_counter =
        qpc_before + ((qpc_after - qpc_before) / UINT64_C(2));
    *calibration = next;
    return AGXW_CLOCK_OK;
}
