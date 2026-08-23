/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC2_IPI_H
#define NTASI_AIC2_IPI_H

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AIC2_FAST_IPI_PENDING UINT64_C(1)

enum ntasi_aic2_ipi_register {
    NTASI_AIC2_IPI_LOCAL,
    NTASI_AIC2_IPI_GLOBAL,
};

struct ntasi_aic2_ipi_request {
    enum ntasi_aic2_ipi_register reg;
    uint64_t value;
};

/*
 * Build the value for SYS_IMP_APL_IPI_RR_LOCAL_EL1 or
 * SYS_IMP_APL_IPI_RR_GLOBAL_EL1. MPIDR Aff0 is the CPU field and Aff1 is the
 * cluster field, matching Asahi's aic_ipi_send_fast().
 */
int ntasi_aic2_build_fast_ipi(uint64_t current_mpidr, uint64_t target_mpidr,
                              bool local_fast_ipi,
                              struct ntasi_aic2_ipi_request *request);

#endif
