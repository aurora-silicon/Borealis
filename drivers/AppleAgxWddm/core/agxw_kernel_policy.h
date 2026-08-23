/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_KERNEL_POLICY_H
#define AGXW_KERNEL_POLICY_H

#include <stdint.h>

#include "agx_uat.h"

typedef enum _AGXW_KERNEL_PROTECTION {
    AgxwKernelFwPrivateRw = 0,
    AgxwKernelGpuRoFwPrivateRw,
    AgxwKernelFwSharedRw,
    AgxwKernelFwSharedRo,
    AgxwKernelGpuSharedRw,
    AgxwKernelGpuFwSharedRw,
    AgxwKernelFwMmioRw,
    AgxwKernelFwMmioRo,
    AgxwKernelFwSharedRwMmioVa,
    AgxwKernelProtectionCount
} AGXW_KERNEL_PROTECTION;

int agxw_kernel_policy_validate(uint64_t device_address, uint64_t length,
                                AGXW_KERNEL_PROTECTION protection);
const struct ntasi_agx_uat_prot *agxw_kernel_policy_protection(
    AGXW_KERNEL_PROTECTION protection);

#endif /* AGXW_KERNEL_POLICY_H */
