/* SPDX-License-Identifier: MIT */
#pragma once
#include <ntddk.h>
#include <wdf.h>

#include "AppleCpuFreqCore.h"
#include "AppleCpuFreqIoctl.h"
#define APPLE_CPUFREQ_PAGE_SIZE 0x1000u
/* Two MMIO pages plus bounded opaque bus metadata. */
#define APPLE_CPUFREQ_MAX_RESOURCE_DESCRIPTORS 8u
#define APPLE_CPUFREQ_CMD_OFFSET 0x20u
#define APPLE_CPUFREQ_POLL_US 2u
#define APPLE_CPUFREQ_POLL_LIMIT 200u
typedef struct
{
    PUCHAR Base;
    ULONG BootLevel, CeilingKHz;
    ULONGLONG LastCommand;
    BOOLEAN Faulted;
} APPLE_CPUFREQ_CLUSTER;
typedef struct
{
    WDFDEVICE Device;
    WDFWAITLOCK Lock;
    BOOLEAN Ready;
    APPLE_CPUFREQ_CLUSTER Clusters[APPLE_CPUFREQ_CLUSTER_COUNT];
} APPLE_CPUFREQ_CONTEXT, *PAPPLE_CPUFREQ_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_CPUFREQ_CONTEXT, AppleCpuFreqGetContext);
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleCpuFreqEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleCpuFreqEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleCpuFreqEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleCpuFreqEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleCpuFreqEvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleCpuFreqEvtIoDeviceControl;
