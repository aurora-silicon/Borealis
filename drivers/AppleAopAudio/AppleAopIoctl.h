/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_IOCTL_H
#define NTASI_APPLE_AOP_IOCTL_H

/*
 * AppleAopAudio private IOCTL surface.
 *
 * The point of this surface is evidence.  Every open question this driver
 * cannot settle offline -- above all "was the AOP already running when Windows
 * started?" and "is aop_dart translating or bypassing?" -- is answered by a
 * register read that PrepareHardware performs and publishes here, so one boot
 * produces the answer whether or not the audio endpoint ever works.
 *
 * There is deliberately no IOCTL that writes a register, starts DMA, or
 * changes the boot policy.  The boot policy lives in the service's registry
 * key (BootPolicy) and is read once, in AddDevice.
 */

#ifndef CTL_CODE
#include <devioctl.h>
#endif

#define NTASI_AOP_DEVICE_TYPE 0x8A12u

/* Read the whole per-boot telemetry block (NTASI_AOP_TELEMETRY_REPORT). */
#define IOCTL_NTASI_AOP_GET_TELEMETRY                                                    \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Re-read the volatile hardware state (ADMAC residue/ring/interrupt status and
 * the DART's per-stream TCR) and return a fresh telemetry block.  Pure reads.
 */
#define IOCTL_NTASI_AOP_REFRESH_STATE                                                    \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Return the PDM parameter set the driver is actually using, including where
 * it came from (ACPI APDM buffer or the compiled-in J414s fallback) and the
 * tap count it validated against filterLengths.
 */
#define IOCTL_NTASI_AOP_GET_PDM_PARAMS                                                   \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

#define NTASI_AOP_TELEMETRY_VERSION 3u

/*
 * 'AOST' as a little-endian ULONG.  The record does NOT begin with this: it
 * sits at offsetof(NTASI_AOP_TELEMETRY_REPORT, Signature), so a decoder must
 * FIND it and subtract that offset to derive the base rather than assuming the
 * blob starts at the struct.  decode-apple-agx-start-telemetry.py:24-32 records
 * why: a decode attempted at an assumed base against a truncated buffer once
 * produced field values that looked entirely plausible and meant nothing.
 */
#define NTASI_AOP_TELEMETRY_SIGNATURE 0x54534F41u

/*
 * WHICH FIELDS WERE ACTUALLY MEASURED.
 *
 * Every group below is set by the one site that performs the read it names.  A
 * field whose group bit is clear was never written, and its zero means "not
 * taken" -- NOT "measured zero".  Without this, seven of the values in this
 * struct read as measurements while unmeasured: `BootMode == 0` decodes as
 * "ATTACH -- adopted a running core", `LastError == 0` decodes as
 * STATUS_SUCCESS, and `RtkitCrashed == 0` decodes as "did not crash", all from
 * memory no code ever touched.  That class of false root cause cost this
 * project four wrong answers on 2026-08-05; AppleBcmWifi carries the same
 * remedy.
 *
 * The decoder prints NOT PRESENT for any field whose group bit is clear.
 */
#define NTASI_AOP_SAMPLED_BOOT_PROBE     (1ull << 0)  /* ASC/MBOX/SRAM one-shot read */
#define NTASI_AOP_SAMPLED_BOOT_PLAN      (1ull << 1)  /* BootMode/Reason/flags decided */
#define NTASI_AOP_SAMPLED_BOOT_POLICY    (1ull << 2)  /* BootPolicy read in AddDevice */
#define NTASI_AOP_SAMPLED_BOOTARGS_SCAN  (1ull << 3)  /* bootargs blob walked */
#define NTASI_AOP_SAMPLED_BOOTARGS_WRITE (1ull << 4)  /* the four keys written back */
#define NTASI_AOP_SAMPLED_RTKIT_HELLO    (1ull << 5)
#define NTASI_AOP_SAMPLED_RTKIT_EPMAP    (1ull << 6)
#define NTASI_AOP_SAMPLED_RTKIT_BOOTED   (1ull << 7)
#define NTASI_AOP_SAMPLED_RTKIT_CRASH    (1ull << 8)  /* crashlog endpoint observed */
#define NTASI_AOP_SAMPLED_RTKIT_ERROR    (1ull << 9)  /* RtkitLastError assigned */
#define NTASI_AOP_SAMPLED_AUDIO_SERVICE  (1ull << 10)
#define NTASI_AOP_SAMPLED_AUDIO_ATTACH   (1ull << 11)
#define NTASI_AOP_SAMPLED_AUDIO_CONFIG   (1ull << 12)
#define NTASI_AOP_SAMPLED_AUDIO_RETCODE  (1ull << 13)
#define NTASI_AOP_SAMPLED_DART_PARAMS    (1ull << 14)
#define NTASI_AOP_SAMPLED_DART_TCR       (1ull << 15)
#define NTASI_AOP_SAMPLED_DART_TTBR      (1ull << 16)
#define NTASI_AOP_SAMPLED_DATAPATH       (1ull << 17)
#define NTASI_AOP_SAMPLED_ADMAC          (1ull << 18)
#define NTASI_AOP_SAMPLED_PLAN           (1ull << 19)
#define NTASI_AOP_SAMPLED_STREAM         (1ull << 20)
#define NTASI_AOP_SAMPLED_POLL           (1ull << 21)  /* the capture DPC ran */
#define NTASI_AOP_SAMPLED_LAST_ERROR     (1ull << 22)
#define NTASI_AOP_SAMPLED_PNP_FLAGS      (1ull << 23)  /* HardwareReady & friends */

/*
 * WHERE THE DRIVER GOT TO, STAMPED AND FLUSHED TO THE REGISTRY *BEFORE* THE
 * ACCESS EACH VALUE NAMES -- NOT AFTER.
 *
 * The whole point is a boot that ends in a data abort or a hang. An in-memory
 * telemetry block read back over an IOCTL tells you nothing if the machine
 * never reaches a prompt, and this driver's first hardware boot is exactly the
 * case where that is a live possibility. AppleBcmWifi learned this on
 * 2026-08-05: it survived an unrecoverable MMIO fault with usable evidence only
 * because it had already flushed its record before the faulting access.
 *
 * So the contract is: Stage is written and ZwFlushKey'd BEFORE the operation it
 * names is attempted. If the machine dies during that operation, the persisted
 * Stage is the operation that killed it. Read it on the next boot with
 *   reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0081\0\Device Parameters"
 * (see tools/decode-apple-aop-audio-start-telemetry.py).
 */
#define NTASI_AOP_STAGE_ENTRY            0u  /* PrepareHardware entered       */
#define NTASI_AOP_STAGE_MAP_RESOURCES    1u  /* about to map the four windows */
#define NTASI_AOP_STAGE_DART_INSPECT     2u  /* about to READ aop_dart        */
#define NTASI_AOP_STAGE_PROBE_BOOT       3u  /* about to READ the ASC/SRAM    */
#define NTASI_AOP_STAGE_BRINGUP          4u  /* about to WRITE the ASC        */
#define NTASI_AOP_STAGE_REFRESH_VOLATILE 5u  /* about to re-read ADMAC/DART   */
#define NTASI_AOP_STAGE_CREATE_CIRCUIT   6u  /* about to publish the endpoint */
#define NTASI_AOP_STAGE_COMPLETE         7u  /* PrepareHardware returned OK   */
#define NTASI_AOP_STAGE_RELEASED         8u  /* ReleaseHardware unmapped      */

/*
 * REG_BINARY value under the devnode's Device Parameters key.
 *
 * V3, not V2: the v2 layout had no signature and no sampled bitmap, so a v2
 * blob decoded with the v3 table would silently report unmeasured fields as
 * measurements.  A new value name means an old blob is never found by the new
 * decoder rather than mis-read by it.
 */
#define NTASI_AOP_TELEMETRY_VALUE L"AppleAopAudioStartTelemetryV3"

/* Mirrors enum ntasi_aop_boot_mode / _reason so a verifier needs no header. */
#define NTASI_AOP_TELEMETRY_BOOT_ATTACH 0u
#define NTASI_AOP_TELEMETRY_BOOT_COLD   1u
#define NTASI_AOP_TELEMETRY_BOOT_REFUSE 2u

/* Why the capture data path is or is not available.  Fail-closed reasons. */
typedef enum _NTASI_AOP_DATAPATH_STATE {
    NtasiAopDataPathUnknown = 0,
    NtasiAopDataPathBypass = 1,        /* aop_dart streams bypass: DVA == PA  */
    NtasiAopDataPathBlockedTranslate = 2, /* DART is translating; refused     */
    NtasiAopDataPathBlockedStreamOff = 3, /* neither translate nor bypass     */
    NtasiAopDataPathBlockedParams = 4,    /* PARAMS did not match T8110/16 KiB */
    NtasiAopDataPathBlockedNoDart = 5,    /* DART window absent                */
} NTASI_AOP_DATAPATH_STATE;

typedef struct _NTASI_AOP_TELEMETRY_REPORT {
    ULONG Version;              /* NTASI_AOP_TELEMETRY_VERSION */
    ULONG Size;                 /* sizeof(NTASI_AOP_TELEMETRY_REPORT) */
    ULONG Signature;            /* NTASI_AOP_TELEMETRY_SIGNATURE, located not assumed */
    ULONG Reserved0;            /* explicit pad: keeps Sampled 8-aligned everywhere */
    ULONGLONG Sampled;          /* bitmap of NTASI_AOP_SAMPLED_*; see above */

    /*
     * THE ONE-SHOT MEASUREMENT (AppleAopBootCore.h).  All five are pure reads
     * taken before anything is written, in this order.
     */
    ULONG CpuControl;           /* ASC  + 0x44                          */
    ULONG I2aControl;           /* MBOX + 0x114                         */
    ULONG A2iControl;           /* MBOX + 0x110                         */
    ULONG BootargsOffset;       /* SRAM + 0x22c                         */
    ULONG BootargsSize;         /* SRAM + 0x230                         */
    ULONG SramLength;           /* length of the mapped SRAM window     */

    ULONG BootMode;             /* NTASI_AOP_TELEMETRY_BOOT_*           */
    ULONG BootReason;           /* enum ntasi_aop_boot_reason           */
    ULONG BootPolicy;           /* enum ntasi_aop_boot_policy as read   */
    UCHAR CpuRunningBefore;     /* CPU_RUN was already set              */
    UCHAR MailboxDirty;         /* IOP had unread messages queued       */
    UCHAR BootargsPlausible;
    UCHAR BootargsPatched;      /* the four T6020 keys were written     */
    ULONG BootargsPatchApplied; /* how many of the four keys landed     */

    /* RTKit */
    ULONG RtkitHelloMinVersion;
    ULONG RtkitHelloMaxVersion;
    ULONG RtkitNegotiatedVersion;
    ULONG RtkitSystemEndpoints; /* bitmap, endpoints < 0x20             */
    ULONG RtkitAppEndpoints;    /* bitmap of (endpoint - 0x20), 0x20..0x3f */
    LONG  RtkitLastError;       /* enum ntasi_asc_result / our own      */
    UCHAR RtkitBooted;
    UCHAR RtkitCrashed;

    /* AFK / EPIC */
    ULONG AudioEndpoint;        /* endpoint that announced "aop-audio"  */
    ULONG AudioChannel;         /* the announce's channel field         */
    ULONG AfkEndpointsStarted;  /* bitmap of (endpoint - 0x20)          */
    UCHAR AudioServiceFound;
    UCHAR AudioAttached;        /* pdm0 + hpai + lpai all attached      */
    UCHAR AudioConfigured;      /* lpai cfg + PDM + decimator accepted  */
    UCHAR AudioLastRetcodeValid;
    ULONG AudioLastRetcode;

    /* aop_dart, all pure reads */
    ULONG DartParams1;
    ULONG DartParams2;
    ULONG DartParams3;
    ULONG DartParams4;
    ULONG DartTcrStreamAop;     /* TCR[0]  */
    ULONG DartTcrStreamAdmac;   /* TCR[10] */
    ULONG DartTtbrStreamAop;
    ULONG DartTtbrStreamAdmac;
    ULONG DataPathState;        /* NTASI_AOP_DATAPATH_STATE */

    /* aop_admac */
    ULONG AdmacImprint;
    ULONG AdmacTxSramSize;
    ULONG AdmacRxSramSize;
    ULONG AdmacChannelResidue;
    ULONG AdmacChannelDescRing;
    ULONG AdmacChannelReportRing;
    ULONG AdmacChannelIntStatus;
    /*
     * CONFIGURATION ECHO, NOT A MEASUREMENT.  Both are assigned from
     * ntasi_aop_capture_channel() / ntasi_aop_capture_irq_index(), which return
     * the compile-time constants NTASI_AOP_MIC_ADMAC_CHANNEL (1) and
     * NTASI_AOP_ADMAC_IRQ_INDEX (2) unconditionally
     * (AppleAopCaptureCore.c:134-142).  ADMAC has no register that reports
     * which channel carries the microphone, so this cannot be read back and
     * the driver is echoing its own constant.  They are deliberately covered
     * by NO sampled bit and the decoder labels them "configured"; an earlier
     * comment here said "must read back as", which invited exactly the reading
     * that the value confirms the hardware agrees.  It does not.
     */
    ULONG AdmacIrqIndex;        /* configured IRQ output index (constant 2) */
    ULONG AdmacChannel;         /* configured ADMAC channel   (constant 1) */

    /* capture plan currently programmed, zero when no stream is running */
    ULONG PlanRate;
    ULONG PlanChannels;
    ULONG PlanPeriodBytes;
    ULONG PlanPeriods;
    ULONG PlanRingBytes;
    ULONG PlanMappedBytes;
    ULONGLONG PlanRingDeviceAddress;

    ULONG StreamState;          /* ACX_STREAM_STATE as last set         */
    ULONGLONG PacketsCompleted;
    ULONG PollTicks;
    ULONG PollOverruns;         /* poll found more than one period done */

    UCHAR CircuitCreated;
    UCHAR HardwareReady;
    UCHAR CaptureAvailable;     /* the data path may actually be armed  */
    UCHAR Stage;                /* NTASI_AOP_STAGE_*, flushed BEFORE the
                                 * access it names. Was Reserved0 in v1. */

    LONG LastError;             /* NTSTATUS as a signed 32-bit value    */
} NTASI_AOP_TELEMETRY_REPORT, *PNTASI_AOP_TELEMETRY_REPORT;

#define NTASI_AOP_IOCTL_COEFF_BYTES 480u

typedef struct _NTASI_AOP_PDM_PARAM_REPORT {
    ULONG Version;
    ULONG Size;

    UCHAR FromAcpi;             /* 1 = APDM buffer, 0 = compiled fallback */
    UCHAR Validated;            /* ntasi_aop_pdm_params_validate passed   */
    UCHAR ChannelCount;
    UCHAR Reserved0;

    ULONG BytesPerSample;
    ULONG ClockSource;
    ULONG PdmFrequency;
    ULONG PdmcFrequency;
    ULONG SlowClockSpeed;
    ULONG FastClockSpeed;
    ULONG ChannelPolaritySelect;
    ULONG ChannelPhaseSelect;
    ULONG FilterLengths;
    ULONG Ratio1;
    ULONG Ratio2;
    ULONG Ratio3;
    ULONG Latency;
    ULONG MicTurnOnTimeMs;
    ULONG MicSettleTimeMs;

    /* The count the platform supplied and the count filterLengths implies. */
    ULONG CoefficientCount;
    ULONG CoefficientCountFromFilterLengths;

    UCHAR Coefficients[NTASI_AOP_IOCTL_COEFF_BYTES];
} NTASI_AOP_PDM_PARAM_REPORT, *PNTASI_AOP_PDM_PARAM_REPORT;

#endif /* NTASI_APPLE_AOP_IOCTL_H */
