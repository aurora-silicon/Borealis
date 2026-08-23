/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Ported from the MIT m1n1 model of Asahi's public fast-IPI contract. */
#include "aic2_ipi.h"

#include <stddef.h>

int ntasi_aic2_build_fast_ipi(uint64_t current_mpidr, uint64_t target_mpidr,
                              bool local_fast_ipi,
                              struct ntasi_aic2_ipi_request *request)
{
    uint64_t current_cluster;
    uint64_t target_cluster;
    uint64_t target_cpu;

    if (request == NULL)
        return -1;
    current_cluster = (current_mpidr >> 8) & UINT64_C(0xff);
    target_cluster = (target_mpidr >> 8) & UINT64_C(0xff);
    target_cpu = target_mpidr & UINT64_C(0xff);

    if (local_fast_ipi && current_cluster == target_cluster) {
        request->reg = NTASI_AIC2_IPI_LOCAL;
        request->value = target_cpu;
    } else {
        request->reg = NTASI_AIC2_IPI_GLOBAL;
        request->value = target_cpu | (target_cluster << 16);
    }
    return 0;
}
