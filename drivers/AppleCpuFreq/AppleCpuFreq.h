/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>

#include "AppleCpuFreqCore.h"
#include "AppleCpuFreqIoctl.h"

#define APPLE_CPUFREQ_TAG 'FpcA'

/* Bounded by APPLE_CPUFREQ_MAX_CLUSTERS in the IOCTL contract. */
#define APPLE_CPUFREQ_MAX_CPUS 32u

/*
 * Per-processor idle/kernel/user accounting, queried once per sample tick.
 * ZwQuerySystemInformation(SystemProcessorPerformanceInformation) is the
 * documented driver API for this (learn.microsoft.com ntddk
 * nf-ntddk-zwquerysysteminformation), but this WDK's km headers do not carry
 * the declaration under the clang /kernel include set, so the contract is
 * declared here verbatim.  The struct layout (48 bytes: five LARGE_INTEGERs
 * + ULONG + implicit pad) and class value 8 have been ABI-stable since NT4
 * and are what the documented user-mode NtQuerySystemInformation shape pins.
 */
typedef struct _NTASI_PROCESSOR_PERF_INFO {
    LARGE_INTEGER IdleTime;
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER DpcTime;
    LARGE_INTEGER InterruptTime;
    ULONG InterruptCount;
} NTASI_PROCESSOR_PERF_INFO, *PNTASI_PROCESSOR_PERF_INFO;

#define NTASI_SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION 8u

NTSYSAPI
NTSTATUS
NTAPI
ZwQuerySystemInformation(
    ULONG SystemInformationClass,
    PVOID SystemInformation,
    ULONG SystemInformationLength,
    PULONG ReturnLength
    );

/* Registry parameter names (driver Parameters key, seeded by the INF). */
#define APPLE_CPUFREQ_PARAM_GOVERNOR        L"Governor"
#define APPLE_CPUFREQ_PARAM_SAMPLE_MS       L"SampleIntervalMs"
#define APPLE_CPUFREQ_PARAM_HEADROOM_PCT    L"HeadroomPct"
#define APPLE_CPUFREQ_PARAM_SATURATION_PCT  L"SaturationPct"
#define APPLE_CPUFREQ_PARAM_DOWN_HYSTERESIS L"DownHysteresis"
#define APPLE_CPUFREQ_PARAM_CLUSTER_INIT    L"ClusterInit"

#define APPLE_CPUFREQ_DEFAULT_SAMPLE_MS       50u
#define APPLE_CPUFREQ_MIN_SAMPLE_MS           20u
#define APPLE_CPUFREQ_MAX_SAMPLE_MS           1000u
#define APPLE_CPUFREQ_DEFAULT_HEADROOM_PCT    125u
#define APPLE_CPUFREQ_DEFAULT_SATURATION_PCT  90u
#define APPLE_CPUFREQ_DEFAULT_DOWN_HYSTERESIS 3u

typedef struct _APPLE_CPUFREQ_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_CPUFREQ_MMIO_CONTEXT, *PAPPLE_CPUFREQ_MMIO_CONTEXT;

typedef struct _APPLE_CPUFREQ_CLUSTER {
    APPLE_CPUFREQ_MMIO_CONTEXT Mmio;
    const struct ntasi_cpufreq_cluster_desc *Desc;
    struct ntasi_cpufreq_gov_config GovConfig;
    struct ntasi_cpufreq_gov_state GovState;
    ULONG TargetPState;   /* last p-state the driver programmed (0 = none yet) */
    ULONG LastBusyPct;    /* 0xFFFFFFFF until the first full sample window */
} APPLE_CPUFREQ_CLUSTER, *PAPPLE_CPUFREQ_CLUSTER;

typedef struct _APPLE_CPUFREQ_CONTEXT {
    WDFDEVICE Device;
    const struct ntasi_cpufreq_chip_desc *Chip;
    APPLE_CPUFREQ_CLUSTER Clusters[APPLE_CPUFREQ_MAX_CLUSTERS];
    ULONG ClusterCount;

    WDFTIMER SampleTimer;
    WDFWAITLOCK Lock;

    /* Global governor config; per-cluster GovConfig copies inherit it plus
     * per-cluster clamps at start and at SET_GOVERNOR time. */
    enum ntasi_cpufreq_governor Governor;
    ULONG SampleIntervalMs;
    ULONG HeadroomPct;
    ULONG SaturationPct;
    ULONG DownHysteresis;
    ULONG ClusterInit;    /* re-apply m1n1's cluster init writes at D0Entry */

    /* Utilization sampler state. */
    ULONG CpuCount;
    BOOLEAN SampleValid;
    /* KMDF refuses periodic timers at passive execution level, so the
     * sampler is a self-re-arming one-shot; this flag (under Lock) is how
     * D0Exit stops the re-arm before waiting the callback out. */
    BOOLEAN SamplerRunning;
    ULONGLONG PrevInterruptTime;
    LARGE_INTEGER PrevIdleTime[APPLE_CPUFREQ_MAX_CPUS];
} APPLE_CPUFREQ_CONTEXT, *PAPPLE_CPUFREQ_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_CPUFREQ_CONTEXT, AppleCpuFreqGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleCpuFreqEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleCpuFreqEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleCpuFreqEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleCpuFreqEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleCpuFreqEvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleCpuFreqEvtIoDeviceControl;
EVT_WDF_TIMER AppleCpuFreqEvtSampleTimer;

NTSTATUS
AppleCpuFreqSetClusterPState(
    PAPPLE_CPUFREQ_CONTEXT Context,
    ULONG ClusterIndex,
    ULONG PStateIndex
    );
