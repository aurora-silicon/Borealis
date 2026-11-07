/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>
/* Include winioctl.h (user mode) or ntddk.h (kernel mode) first. */
#define APPLE_CPUFREQ_ABI_VERSION 1u
#define APPLE_CPUFREQ_FLAG_COMMANDED_ONLY 1u
#define APPLE_CPUFREQ_FLAG_FAULTED 2u
#define APPLE_CPUFREQ_FLAG_COMMAND_WRITTEN 4u
#define APPLE_CPUFREQ_CLUSTER_COUNT 2u
#define APPLE_CPUFREQ_MAX_OPPS 19u
#define IOCTL_APPLE_CPUFREQ_QUERY CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_APPLE_CPUFREQ_SET                                                                              \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
/* {4D7F1255-A4DA-4B47-91B8-3C7C64277842} */
static const GUID GUID_DEVINTERFACE_APPLE_CPUFREQ = {
    0x4d7f1255, 0xa4da, 0x4b47, {0x91, 0xb8, 0x3c, 0x7c, 0x64, 0x27, 0x78, 0x42}};
typedef struct
{
    uint32_t Version, Size, Cluster, Level;
    uint32_t Reserved[2];
} APPLE_CPUFREQ_SET_REQUEST;
typedef struct
{
    uint32_t Version, Size, Cluster, Level;
    uint64_t Before, After;
    uint32_t PollReads, Flags;
} APPLE_CPUFREQ_SET_RESULT;
/* Cluster 0 = E controller, 1 = P controller, not Windows CPU ordinals.
 * OppKHz[index] is level index+1. CurrentKHz is commanded, not measured. */
typedef struct
{
    uint32_t BootLevel, CurrentLevel, CurrentKHz, CeilingKHz;
    uint32_t OppCount, Flags;
    uint64_t Command;
    uint32_t OppKHz[APPLE_CPUFREQ_MAX_OPPS];
    uint32_t Reserved;
} APPLE_CPUFREQ_CLUSTER_INFO;
typedef struct
{
    uint32_t Version, Size, Flags, ClusterCount;
    APPLE_CPUFREQ_CLUSTER_INFO Clusters[APPLE_CPUFREQ_CLUSTER_COUNT];
} APPLE_CPUFREQ_QUERY_RESULT;

/* Read-only Windows processor identity; indices are not ACPI UIDs or clusters. */
#define APPLE_CPUFREQ_TOPOLOGY_COUNT 10u
#define APPLE_CPUFREQ_MPIDR_AFFINITY_MASK 0x000000ff00ffffffull
#define IOCTL_APPLE_CPUFREQ_TOPOLOGY CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_READ_DATA)
typedef struct
{
    uint32_t Group, Number, Index, Reserved;
    uint64_t Mpidr;
} APPLE_CPUFREQ_PROCESSOR_ID;
typedef struct
{
    uint32_t Version, Size, Count, Reserved;
    APPLE_CPUFREQ_PROCESSOR_ID Cpu[APPLE_CPUFREQ_TOPOLOGY_COUNT];
} APPLE_CPUFREQ_TOPOLOGY_RESULT;
