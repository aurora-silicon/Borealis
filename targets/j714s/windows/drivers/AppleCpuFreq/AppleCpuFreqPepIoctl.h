/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>
#define APPLE_CPUFREQ_PEP_STATUS_VERSION 1u
#define IOCTL_APPLE_CPUFREQ_PEP_GET_STATUS ((0x8a31u<<16)|(1u<<14)|(0x800u<<2))
typedef struct {
    uint32_t Minimum,Maximum,Members,Current;
    uint64_t Requests,Failures;
    int32_t LastStatus;
    uint32_t Reserved;
} APPLE_CPUFREQ_PEP_DOMAIN_STATUS;
typedef struct {
    uint32_t Version,Domains,RegisteredProcessors;
    int32_t RegistrationStatus;
    uint64_t Notifications[64];
    APPLE_CPUFREQ_PEP_DOMAIN_STATUS Domain[8];
} APPLE_CPUFREQ_PEP_STATUS;
_Static_assert(sizeof(APPLE_CPUFREQ_PEP_DOMAIN_STATUS)==40,"PEP domain status ABI");
_Static_assert(sizeof(APPLE_CPUFREQ_PEP_STATUS)==848,"PEP status ABI");
