/* SPDX-License-Identifier: MIT */
#pragma once
#include <ntddk.h>
#define APPLE_CPUFREQ_MAX_CPUS 64
#define APPLE_CPUFREQ_MAX_DOMAINS 8
typedef struct { ULONG Minimum,Maximum,Members; } APPLE_CPUFREQ_DOMAIN_CAPS;
NTSTATUS AppleCpuFreqBackendInitialize(ULONG *Domains);
BOOLEAN AppleCpuFreqBackendDomainCaps(ULONG Domain,APPLE_CPUFREQ_DOMAIN_CAPS *Caps);
BOOLEAN AppleCpuFreqBackendIdentifyProcessor(PCUNICODE_STRING Name,ULONG *Uid,ULONG *Domain);
NTSTATUS AppleCpuFreqBackendSet(ULONG Domain,ULONG State);
ULONG AppleCpuFreqBackendCurrent(ULONG Domain);

/* Completed configured frequency, in MHz; state=0 selects current. */
ULONG AppleCpuFreqBackendFrequency(ULONG Domain,ULONG State);
