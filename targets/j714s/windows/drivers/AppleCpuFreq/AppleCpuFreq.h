/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleCpuFreqCore.h"

#define APPLE_CPUFREQ_TAG 'FpcA'

/* One mapped MMIO region, generically. Which region (if the ACPI companion
 * device exposes more than one _CRS memory resource) corresponds to which
 * CPU cluster's base address is a NEEDS-HARDWARE fact -- see
 * AppleCpuFreqEvtPrepareHardware in AppleCpuFreq.c. */
typedef struct _APPLE_CPUFREQ_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_CPUFREQ_MMIO_CONTEXT, *PAPPLE_CPUFREQ_MMIO_CONTEXT;

typedef struct _APPLE_CPUFREQ_CONTEXT {
    WDFDEVICE Device;
    APPLE_CPUFREQ_MMIO_CONTEXT Cluster;
    ULONG MemoryResourceCount;

    /*
     * NEEDS-HARDWARE: which ntasi_cpufreq_pstate_params set (S5L8960X/DUAL/
     * SINGLE) applies to this SoC's clusters is a chip_id fact cpufreq.c
     * switches on; T6050 is not yet one of its named cases (see
     * AppleCpuFreqCore.h's header comment). Left unset (NULL) until an ADT/
     * ACPI-supplied chip identification path exists.
     */
    const struct ntasi_cpufreq_pstate_params *Params;
} APPLE_CPUFREQ_CONTEXT, *PAPPLE_CPUFREQ_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_CPUFREQ_CONTEXT, AppleCpuFreqGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleCpuFreqEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleCpuFreqEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleCpuFreqEvtReleaseHardware;

NTSTATUS
AppleCpuFreqSetClusterPState(
    PAPPLE_CPUFREQ_CONTEXT Context,
    ULONG PStateIndex
    );
