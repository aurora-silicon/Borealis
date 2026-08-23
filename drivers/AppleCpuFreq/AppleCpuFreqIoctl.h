/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * User-visible control surface for the Apple SoC CPU DVFS driver.
 * Shared verbatim between the KMDF driver and any user-mode consumer (for
 * example a frequency status tool or a power-plan agent switching
 * governors).
 */

/* {b2fa9ac2-6f30-4f7a-9d4f-302cbb0e4f11} */
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_CPUFREQ,
    0xb2fa9ac2, 0x6f30, 0x4f7a,
    0x9d, 0x4f, 0x30, 0x2c, 0xbb, 0x0e, 0x4f, 0x11);

#define APPLE_CPUFREQ_DEVICE_TYPE 0x8a35u

#define IOCTL_APPLE_CPUFREQ_QUERY_STATUS \
    CTL_CODE(APPLE_CPUFREQ_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_CPUFREQ_SET_GOVERNOR \
    CTL_CODE(APPLE_CPUFREQ_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_APPLE_CPUFREQ_SET_PSTATE \
    CTL_CODE(APPLE_CPUFREQ_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_APPLE_CPUFREQ_QUERY_TABLE \
    CTL_CODE(APPLE_CPUFREQ_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)

/* Governor values mirror enum ntasi_cpufreq_governor. */
#define APPLE_CPUFREQ_GOVERNOR_ONDEMAND    0u
#define APPLE_CPUFREQ_GOVERNOR_PERFORMANCE 1u
#define APPLE_CPUFREQ_GOVERNOR_POWERSAVE   2u
#define APPLE_CPUFREQ_GOVERNOR_USERSPACE   3u

#define APPLE_CPUFREQ_MAX_CLUSTERS 8u
#define APPLE_CPUFREQ_MAX_OPPS     32u

typedef struct _APPLE_CPUFREQ_CLUSTER_STATUS {
    /* Cluster name, NUL-terminated ("ECPU0"/"PCPU0"/"PCPU1" on t6020). */
    CHAR Name[8];
    /* Current p-state as reported by the cluster STATUS register. */
    UINT32 CurrentPState;
    /* P-state the governor most recently programmed. */
    UINT32 TargetPState;
    /* Live cluster clock from the PLL factor register, in kHz. */
    UINT32 PllKhz;
    /* Busiest member CPU's utilization over the last sample window, 0-100.
     * 0xFFFFFFFF = not yet measured (no sample window has completed). */
    UINT32 BusyPct;
    /* Table bounds after registry clamps. */
    UINT32 MinPState;
    UINT32 MaxPState;
    UINT32 OppCount;
    UINT32 Reserved;
} APPLE_CPUFREQ_CLUSTER_STATUS, *PAPPLE_CPUFREQ_CLUSTER_STATUS;

typedef struct _APPLE_CPUFREQ_STATUS {
    UINT32 Governor;
    UINT32 SampleIntervalMs;
    UINT32 ClusterCount;
    UINT32 Reserved;
    APPLE_CPUFREQ_CLUSTER_STATUS Clusters[APPLE_CPUFREQ_MAX_CLUSTERS];
} APPLE_CPUFREQ_STATUS, *PAPPLE_CPUFREQ_STATUS;

typedef struct _APPLE_CPUFREQ_SET_GOVERNOR_IN {
    UINT32 Governor;
} APPLE_CPUFREQ_SET_GOVERNOR_IN, *PAPPLE_CPUFREQ_SET_GOVERNOR_IN;

/* Only honored while the userspace governor is active; refused otherwise. */
typedef struct _APPLE_CPUFREQ_SET_PSTATE_IN {
    UINT32 ClusterIndex;
    UINT32 PState;
} APPLE_CPUFREQ_SET_PSTATE_IN, *PAPPLE_CPUFREQ_SET_PSTATE_IN;

typedef struct _APPLE_CPUFREQ_QUERY_TABLE_IN {
    UINT32 ClusterIndex;
} APPLE_CPUFREQ_QUERY_TABLE_IN, *PAPPLE_CPUFREQ_QUERY_TABLE_IN;

typedef struct _APPLE_CPUFREQ_OPP {
    UINT32 PState;
    UINT32 Mhz;
} APPLE_CPUFREQ_OPP, *PAPPLE_CPUFREQ_OPP;

typedef struct _APPLE_CPUFREQ_TABLE {
    UINT32 ClusterIndex;
    UINT32 OppCount;
    APPLE_CPUFREQ_OPP Opps[APPLE_CPUFREQ_MAX_OPPS];
} APPLE_CPUFREQ_TABLE, *PAPPLE_CPUFREQ_TABLE;
