/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_IOCTL_H
#define NTASI_APPLE_MCA_IOCTL_H

/*
 * AppleMcaAudio private IOCTL surface.
 *
 * The whole point of this surface is evidence: it lets the hardware test order
 * in drivers/AppleMcaAudio/README.md section 12 be executed and recorded without
 * making a sound.  There is deliberately no IOCTL that unmutes an amplifier or
 * starts DMA.
 */

#ifndef CTL_CODE
#include <devioctl.h>
#endif

#define NTASI_MCA_DEVICE_TYPE 0x8A11u

/* Read the whole per-boot telemetry block (NTASI_MCA_TELEMETRY_REPORT). */
#define IOCTL_NTASI_MCA_GET_TELEMETRY                                                    \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Re-read the volatile per-amplifier registers (die temperature and latched
 * faults) and return a fresh telemetry block.  Read-only on the hardware side.
 */
#define IOCTL_NTASI_MCA_REFRESH_AMP_STATE                                                \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Report the safety posture: which gates are open, and what the clamp bounds
 * compiled into this binary are.  A verifier can compare these against the
 * values in drivers/AppleMcaAudio/README.md section 8 without trusting the INF.
 */
#define IOCTL_NTASI_MCA_GET_SAFETY_POSTURE                                               \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Report the state of the two capture paths: the SIO DART domain, the I/V sense
 * ring that arms the thermal supervisor, the CS42L84, and the ACX endpoint.
 * Read-only, like everything else here.
 */
#define IOCTL_NTASI_MCA_GET_CAPTURE_STATE                                                \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)

#define NTASI_MCA_TELEMETRY_VERSION 1u
#define NTASI_MCA_AMP_COUNT 6u

typedef struct _NTASI_MCA_TELEMETRY_REPORT {
    ULONG Version;              /* NTASI_MCA_TELEMETRY_VERSION */
    ULONG Size;                 /* sizeof(NTASI_MCA_TELEMETRY_REPORT) */

    ULONG ClusterCount;
    ULONG AdmacImprint;
    ULONG AdmacTxSramSize;
    ULONG AdmacRxSramSize;

    ULONG PmgrBefore[10];
    ULONG PmgrAfter[10];
    ULONG PmgrFailedOffset;

    ULONG ClusterStatus[6];
    ULONG SyncgenStatus[6];
    ULONG NcoCtrl[6];

    ULONG AmpProbeMask;
    UCHAR AmpTemp[NTASI_MCA_AMP_COUNT];
    UCHAR AmpLatchedFault[NTASI_MCA_AMP_COUNT];
    UCHAR AmpDvcReadback[NTASI_MCA_AMP_COUNT];
    UCHAR AmpGainReadback[NTASI_MCA_AMP_COUNT];

    UCHAR ClkMuxWindowPresent;
    UCHAR RenderPermitted;
    UCHAR AmpsInitialised;
    UCHAR HardwareReady;

    LONG  LastError;            /* NTSTATUS as a signed 32-bit value */
} NTASI_MCA_TELEMETRY_REPORT, *PNTASI_MCA_TELEMETRY_REPORT;

typedef struct _NTASI_MCA_SAFETY_POSTURE {
    ULONG Version;
    ULONG Size;

    /* The compiled-in clamp bounds. */
    ULONG DvcFloor;             /* must be 40  (-20 dB) */
    ULONG DvcResting;           /* must be 200 (~-100 dB) */
    ULONG DvcChipMax;           /* 201 */
    ULONG AmpGainCeiling;       /* must be 15  (+18.5 dBV) */
    ULONG AmpGainChipMax;       /* 20 (+21.0 dBV) -- what we refuse to use */

    /* Which gates are open.  Render requires both to be 1. */
    UCHAR AcpiRenderOptIn;
    UCHAR RegistryRenderOptIn;
    UCHAR RenderPermitted;
    UCHAR ThermalProtectionPresent; /* 1 once the in-driver supervisor is armed */
} NTASI_MCA_SAFETY_POSTURE, *PNTASI_MCA_SAFETY_POSTURE;

/*
 * The capture report.  This is the evidence a single boot needs to answer, in
 * order: did the SSDT publish the capture windows; was the SIO DART takeable;
 * did the I/V sense ring run; did enough blocks arrive to arm the thermal
 * supervisor; did the CS42L84 answer; is there a microphone endpoint.
 */
#define NTASI_MCA_CAPTURE_VERSION 1u

typedef struct _NTASI_MCA_CAPTURE_REPORT {
    ULONG Version;
    ULONG Size;

    /* SIO DART, stream 2 (the audio ADMAC's IOMMU stream). */
    ULONG DartParams[4];        /* PARAMS1..4 as found */
    ULONG DartProtect;          /* bit 0 set == TCR/TTBR locked by firmware */
    ULONG DartTcrBefore;
    ULONG DartTtbrBefore;
    ULONG DartTcrAfter;
    ULONG DartTtbrAfter;
    LONG  DartStatus;           /* NTSTATUS */
    LONG  DmaStatus;            /* NTSTATUS: the contiguous arena */
    ULONG64 DmaArenaPhysical;
    ULONG   DmaArenaLength;

    /* I/V sense: MCA cluster 0 RXA, ADMAC channel 1, 12 x int16. */
    ULONG64 SenseIova;
    ULONG64 SensePeriodsDone;
    ULONG   SenseBlocksSubmitted;
    LONG    SenseStatus;

    /* Headset microphone: MCA cluster 2 RXB, ADMAC channel 11, 1 x int32. */
    ULONG64 MicIova;
    ULONG64 MicPeriodsDone;
    LONG    JackStatus;
    ULONG   JackDeviceId;       /* 0x42a84 when a CS42L84 answered on i2c2 */
    UCHAR   JackRevision;
    UCHAR   JackPlugStatus;     /* raw TSRS_PLUG_STATUS */
    UCHAR   JackHeadsetType;    /* 0 none, 1 headphone, 2 headset (mic present) */

    UCHAR   CaptureResourcesPresent;
    UCHAR   DartInstalled;
    UCHAR   SenseRunning;
    UCHAR   MicRunning;
    UCHAR   SafetyArmed;
    UCHAR   AcxCircuitCreated;
} NTASI_MCA_CAPTURE_REPORT, *PNTASI_MCA_CAPTURE_REPORT;

#endif /* NTASI_APPLE_MCA_IOCTL_H */
