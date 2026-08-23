/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_AUDIO_H
#define NTASI_APPLE_MCA_AUDIO_H

/*
 * AppleMcaAudio -- J414s (M2 Pro / T6020) speaker and jack audio adapter.
 *
 * KMDF hardware bring-up driver.  This is deliberately NOT yet a PortCls audio
 * endpoint: see README.md, "What this driver is and is not", for the model
 * decision and for the exact PortCls integration spec that goes on top of it.
 * drivers/AppleMcaAudio/README.md carries every register and constant.
 *
 * SAFETY: this driver never unmutes the internal speaker amplifiers and never
 * starts the render DMA unless ALL of the following hold:
 *   - the ACPI _DSD carries ntasp,mca-allow-render = 1, and
 *   - the service's registry key carries AllowSpeakerRender = 1, and
 *   - the voice-coil thermal supervisor in AppleMcaSpeakerSafety.{c,h} is
 *     armed, untripped, and has been fed a live I/V sense block within the
 *     last NTASI_SPKSAFE_LEASE_MS.
 * The first two default to absent/0 and the third starts closed.  See
 * AppleSpeakerSafetyCore.h and README.md.
 */

#include <ntddk.h>
#include <wdf.h>
#include <acx.h>

#include "AppleAdmacCore.h"
#include "AppleCs42l84Core.h"
#include "AppleMcaCaptureCore.h"
#include "AppleMcaCore.h"
#include "AppleMcaDmaCore.h"
#include "AppleNcoCore.h"
#include "AppleSpeakerSafetyCore.h"
#include "AppleTas2764Core.h"
#include "../AppleDart/AppleDartRuntimeCore.h"

#define NTASI_MCA_POOL_TAG 'aCMA' /* "AMCa" */

/* Number of _CRS memory resources AppleMcaEvtStartDevice requires, in order. */
#define NTASI_MCA_RES_MCA_CLUSTERS 0u
#define NTASI_MCA_RES_MCA_SWITCH   1u
#define NTASI_MCA_RES_ADMAC        2u
#define NTASI_MCA_RES_NCO          3u
#define NTASI_MCA_RES_PMGR_EAST    4u
#define NTASI_MCA_RES_I2C1         5u
#define NTASI_MCA_RES_I2C3         6u
#define NTASI_MCA_RES_GPIO_AP      7u
#define NTASI_MCA_RES_REQUIRED     8u
/* Ninth window: the ADT /arm-io/mca-switch clock-mux registers.
 * See drivers/AppleMcaAudio/README.md section 3 -- its address is not derivable
 * from the Linux DT, so this driver treats it as optional and fails open. */
#define NTASI_MCA_RES_CLK_MUX      8u
/*
 * Windows 9..11 are what the CAPTURE paths need, and they are all-or-nothing:
 * an SSDT either publishes the whole set or publishes none of them.  Because
 * the resource list is matched positionally, a partial set would silently
 * shift the meaning of every index after the gap, so
 * AppleMcaMapResources() accepts exactly 8, 9 or 12 windows and refuses to
 * guess about anything in between.
 *
 *    9: i2c2, 0x39b048000 + 0x4000     -- the CS42L84 jack codec at 0x4b
 *   10: pinctrl_nub, 0x29e1f0000 + 0x4000 -- the codec's reset line is pin 8
 *   11: sio_dart, 0x39b008000 + 0x4000 -- ADMAC's IOMMU; its stream is SID 2
 */
#define NTASI_MCA_RES_I2C2         9u
#define NTASI_MCA_RES_GPIO_NUB     10u
#define NTASI_MCA_RES_SIO_DART     11u
#define NTASI_MCA_RES_CAPTURE_SET  12u
#define NTASI_MCA_RES_MAX          12u

/* pmgr_east power-state register offsets (docs section 2). */
#define NTASI_MCA_PS_SIO       0x1C0u
#define NTASI_MCA_PS_I2C1      0x208u
#define NTASI_MCA_PS_I2C2      0x210u
#define NTASI_MCA_PS_I2C3      0x218u
#define NTASI_MCA_PS_AUDIO_P   0x270u
#define NTASI_MCA_PS_SIO_ADMA  0x278u
#define NTASI_MCA_PS_MCA0      0x398u
#define NTASI_MCA_PS_MCA1      0x3A0u
#define NTASI_MCA_PS_MCA2      0x3A8u
/*
 * ps_mca3 exists in the PMGR register map but the live ADT instantiates only
 * mca0/mca1/mca2 on this machine: there is no fourth cluster to power.  The
 * offset is recorded so nobody re-derives it, and is deliberately never used.
 */
#define NTASI_MCA_PS_MCA3_UNUSED 0x3B0u

/*
 * apple,pmgr-pwrstate register model, matching this repo's ApplePmgr driver and
 * m1n1 src/pmgr.c: TARGET_PS in bits [3:0], ACTUAL_PS in bits [7:4].
 * PS_ACTIVE == 0xf, PS_PWRGATE == 0x0.
 */
#define NTASI_MCA_PMGR_TARGET_PS_MASK  0x0000000Fu
#define NTASI_MCA_PMGR_ACTUAL_PS_MASK  0x000000F0u
#define NTASI_MCA_PMGR_ACTUAL_PS_SHIFT 4u
#define NTASI_MCA_PMGR_PS_ACTIVE       0xFu
#define NTASI_MCA_PMGR_PS_PWRGATE      0x0u
/* m1n1 pmgr.c polls for the state change with a generous timeout. */
#define NTASI_MCA_PMGR_TIMEOUT_US      10000u

/* J414s GPIO pins on pinctrl_ap (t602x-j414-j416.dtsi:58-90). */
#define NTASI_MCA_GPIO_SPEAKER_SDZ 57u
#define NTASI_MCA_GPIO_SPEAKER_IRQ 58u
#define NTASI_MCA_GPIO_JACK_IRQ    59u
/*
 * The CS42L84's reset line is on the OTHER pin controller.  J414s overrides
 * the J314 value: `reset-gpios = <&pinctrl_nub 8>` (t602x-j414-j416.dtsi:87-90;
 * J314 used nub 4).  Confirmed first-hand by the live ADT, which resolves
 * function-reset on the codec node to nub GPIO 8.  Driving pin 8 of
 * pinctrl_ap instead would reset something else entirely.
 */
#define NTASI_MCA_GPIO_NUB_JACK_RESET 8u
/* DT startup-delay-us on the SDZ regulator, plus tas2764.c's own 1-2 ms. */
#define NTASI_MCA_SDZ_SETTLE_US  5000u
#define NTASI_MCA_RESET_SETTLE_US 2000u

/* apple,pinctrl register model, matching this repo's AppleGpio driver. */
#define NTASI_MCA_GPIO_REG_STRIDE   4u
#define NTASI_MCA_GPIO_DATA_MASK    0x00000001u
#define NTASI_MCA_GPIO_MODE_SHIFT   1u
#define NTASI_MCA_GPIO_MODE_MASK    0x0000000Eu
#define NTASI_MCA_GPIO_MODE_OUTPUT  1u
#define NTASI_MCA_GPIO_PERIPH_MASK  0x00000060u

/* Default stream format.  48 kHz / 32-bit / 2 channels for the host-visible
 * endpoint; the six-amp TDM frame is an internal detail. */
#define NTASI_MCA_DEFAULT_RATE      48000u
#define NTASI_MCA_DEFAULT_BITS      32u
#define NTASI_MCA_DEFAULT_CHANNELS  2u

/* ---- capture geometry -------------------------------------------------- */

/*
 * The I/V sense block size is not a tuning knob: AppleSpeakerSafetyCore models
 * one block at a time and ntasi_spksafe_j414s_globals.period is 4096 frames,
 * which is what speakersafetyd reads.  A different DMA period would either
 * split a model block across two DMA periods or run the model on a partial
 * one.
 */
#define NTASI_MCA_SENSE_PERIOD_FRAMES 4096u
/*
 * Ring depth.  Three periods is 256 ms of slack against a 10 ms poll, and the
 * whole ring is one contiguous allocation, so this is also the thing that
 * decides whether the allocation succeeds at all.  Two is the fallback.
 */
#define NTASI_MCA_SENSE_PERIODS       3u
#define NTASI_MCA_SENSE_PERIODS_MIN   2u

/* The microphone endpoint's DMA period.  1024 frames is 21 ms at 48 kHz. */
#define NTASI_MCA_MIC_PERIOD_FRAMES 1024u
#define NTASI_MCA_MIC_PERIODS       4u

/* How often the capture rings are drained.  There is no interrupt: see
 * README.md, "No interrupt by design". */
#define NTASI_MCA_CAPTURE_TIMER_MS 10u

/* Highest physical address a DART leaf PTE can express on T8110 (the offset
 * field is bits [39:10]), so the contiguous arena must live below it. */
#define NTASI_MCA_DMA_MAX_PHYSICAL 0xFFFFFFFFFFull

/* Per-boot telemetry.  Every field is filled during StartDevice and is the
 * evidence the hardware test order in docs section 12 asks for. */
typedef struct _NTASI_MCA_TELEMETRY {
    ULONG  ClusterCount;          /* derived from the _CRS window size */
    ULONG  AdmacImprint;          /* ADMAC REG_IMPRINT */
    ULONG  AdmacTxSramSize;
    ULONG  AdmacRxSramSize;
    ULONG  PmgrBefore[10];        /* pwrstate registers before the raise */
    ULONG  PmgrAfter[10];         /* ... and after */
    ULONG  PmgrFailedOffset;      /* first domain that would not settle, or 0 */
    ULONG  ClusterStatus[NTASI_MCA_MAX_CLUSTERS];   /* REG_STATUS read-back */
    ULONG  SyncgenStatus[NTASI_MCA_MAX_CLUSTERS];   /* REG_SYNCGEN_STATUS */
    ULONG  NcoCtrl[NTASI_MCA_MAX_CLUSTERS];         /* NCO REG_CTRL read-back */
    ULONG  AmpProbeMask;          /* bit N set if amp N answered on I2C */
    UCHAR  AmpTemp[NTASI_TAS2764_J414S_AMP_COUNT];  /* page 0 reg 0x56 raw */
    UCHAR  AmpLatchedFault[NTASI_TAS2764_J414S_AMP_COUNT]; /* reg 0x49 */
    UCHAR  AmpDvcReadback[NTASI_TAS2764_J414S_AMP_COUNT];  /* reg 0x1a */
    UCHAR  AmpGainReadback[NTASI_TAS2764_J414S_AMP_COUNT]; /* reg 0x03 */
    BOOLEAN ClkMuxWindowPresent;
    BOOLEAN RenderPermitted;
    BOOLEAN AmpsInitialised;
    NTSTATUS LastError;

    /* ---- capture evidence ---------------------------------------------- */
    ULONG   DartParams[4];        /* PARAMS1..4 as found */
    ULONG   DartProtect;          /* PROTECT as found; bit 0 locks TCR/TTBR */
    ULONG   DartTcrBefore;        /* TCR[SID 2] as found */
    ULONG   DartTtbrBefore;       /* TTBR[SID 2] as found */
    ULONG   DartTcrAfter;
    ULONG   DartTtbrAfter;
    NTSTATUS DartStatus;          /* why the domain was or was not installed */
    NTSTATUS DmaStatus;           /* why the arena was or was not allocated */
    ULONG64 DmaArenaPhysical;
    ULONG   DmaArenaLength;
    ULONG64 SenseIova;
    ULONG64 MicIova;
    ULONG64 SensePeriodsDone;
    ULONG64 MicPeriodsDone;
    ULONG   SenseBlocksSubmitted;
    NTSTATUS SenseStatus;
    NTSTATUS JackStatus;
    ULONG   JackDeviceId;         /* 0x42a84 when the CS42L84 answered */
    UCHAR   JackRevision;
    UCHAR   JackPlugStatus;
    UCHAR   JackHeadsetType;      /* enum ntasi_cs42l84_hs_type */
    BOOLEAN CaptureResourcesPresent;
    BOOLEAN DartInstalled;
    BOOLEAN SenseRunning;
    BOOLEAN MicRunning;
    BOOLEAN SafetyArmed;
    BOOLEAN AcxCircuitCreated;
} NTASI_MCA_TELEMETRY, *PNTASI_MCA_TELEMETRY;

/* One polled capture stream: its topology, its ring and its buffer. */
typedef struct _NTASI_MCA_CAPTURE {
    const struct ntasi_mca_capture_desc *Desc;
    struct ntasi_mca_ring Ring;
    PVOID   BufferVa;         /* host view of the ring buffer */
    ULONG64 BufferIova;       /* what ADMAC is given */
    ULONG   BufferLength;
    ULONG   Carveout;         /* ADMAC SRAM carveout register value */
    ULONG   SampleRate;
    BOOLEAN Configured;
    BOOLEAN Running;
} NTASI_MCA_CAPTURE, *PNTASI_MCA_CAPTURE;

/* Adapter-wide context, allocated by AddDevice and shared with the miniports. */
typedef struct _NTASI_MCA_ADAPTER {
    WDFDEVICE           Device;
    PVOID               Mapped[NTASI_MCA_RES_MAX];
    ULONG               MappedLength[NTASI_MCA_RES_MAX];
    ULONG               ResourceCount;

    ULONG               ClusterCount;
    struct ntasi_nco_tables NcoTables;

    /*
     * Safety gate, part one.  RenderPermitted is the AND of the ACPI _DSD
     * opt-in and the service registry opt-in.  Default FALSE.  It is necessary
     * but NOT sufficient: AppleMcaSafetyRenderPermitted() also requires the
     * thermal supervisor below to be armed and current.
     */
    BOOLEAN             RenderPermitted;
    BOOLEAN             HardwareReady;

    /*
     * Safety gate, part two: the voice-coil thermal protection.  This is the
     * Windows stand-in for Asahi's speakersafetyd, moved into the driver
     * because Windows has no daemon to hold a lease.  It starts closed and
     * latches closed on any fault; see AppleMcaSpeakerSafety.h.
     */
    struct ntasi_spksafe_supervisor Safety;
    UCHAR               SafetyProgrammedDvc[NTASI_SPKSAFE_SPEAKER_COUNT];
    WDFTIMER            SafetyTimer;

    /*
     * ---- capture ------------------------------------------------------
     *
     * LOCK ORDER: CaptureLock then HwLock, never the other way round.  The
     * capture drain holds CaptureLock and calls into AppleMcaSpeakerSafety,
     * which takes HwLock itself; nothing that holds HwLock ever reaches back
     * into the capture path.
     */
    WDFSPINLOCK         CaptureLock;
    WDFTIMER            CaptureTimer;

    /* One contiguous, 16-KiB-aligned allocation holding the DART tables and
     * both ring buffers.  `Raw` is what must be freed. */
    PVOID               DmaArenaRaw;
    ULONG               DmaArenaRawLength;
    PVOID               DmaArena;
    ULONG               DmaArenaLength;
    ULONG64             DmaArenaPhysical;

    struct ntasi_dart_runtime Dart;
    UCHAR               DartUsed[NTASI_DART_USED_BYTES];
    BOOLEAN             DartInstalled;
    BOOLEAN             CaptureResourcesPresent;

    uint32_t            AdmacRxCarveoutBitmap;
    ULONG               SensePeriods; /* how many the arena actually holds */

    NTASI_MCA_CAPTURE   Sense;
    NTASI_MCA_CAPTURE   Mic;

    /* Staging buffer the thermal model reads.  The model must see one
     * contiguous 4096-frame block; copying out of the ring means a wrap can
     * never split it, and means the DMA buffer is not aliased while the model
     * runs over it. */
    SHORT              *SenseBlock;
    ULONG               SenseBlockFrames;
    ULONG               SenseBlocksSubmitted;
    BOOLEAN             SafetyArmed;

    /* CS42L84 state, owned by AppleMcaJack.c. */
    BOOLEAN             JackReady;
    UCHAR               JackTipState;
    UCHAR               JackRingState;
    UCHAR               JackHeadsetType;

    /* ACX capture endpoint, owned by AppleMcaAcx.c. */
    PVOID               AcxCircuit;      /* ACXCIRCUIT; opaque here */
    PVOID               AcxStreamContext;
    BOOLEAN             AcxStreamRunning;

    WDFSPINLOCK         HwLock;
    NTASI_MCA_TELEMETRY Telemetry;
} NTASI_MCA_ADAPTER, *PNTASI_MCA_ADAPTER;

/* ---- AppleMcaHw.c: MMIO / PMGR / GPIO / I2C ---------------------------- */

ULONG    AppleMcaRead32(PVOID Base, ULONG Offset);
VOID     AppleMcaWrite32(PVOID Base, ULONG Offset, ULONG Value);
VOID     AppleMcaModify32(PVOID Base, ULONG Offset, ULONG Mask, ULONG Value);

NTSTATUS AppleMcaPmgrRaise(PNTASI_MCA_ADAPTER Adapter, ULONG Offset);
NTSTATUS AppleMcaPmgrLower(PNTASI_MCA_ADAPTER Adapter, ULONG Offset);
NTSTATUS AppleMcaPowerUpChain(PNTASI_MCA_ADAPTER Adapter);
VOID     AppleMcaPowerDownChain(PNTASI_MCA_ADAPTER Adapter);

NTSTATUS AppleMcaGpioSetOutput(PNTASI_MCA_ADAPTER Adapter, ULONG Pin, BOOLEAN High);
NTSTATUS AppleMcaGpioSetOutputOn(PNTASI_MCA_ADAPTER Adapter, ULONG ResourceIndex,
                                 ULONG Pin, BOOLEAN High);

NTSTATUS AppleMcaI2cWrite(PVOID I2cBase, UCHAR Address, const UCHAR *Bytes, ULONG Count);
NTSTATUS AppleMcaI2cReadReg(PVOID I2cBase, UCHAR Address, UCHAR Reg, UCHAR *Value);
/* Flat 16-bit register index (the CS42L84), big-endian on the wire. */
NTSTATUS AppleMcaI2cWriteReg16(PVOID I2cBase, UCHAR Address, USHORT Reg, UCHAR Value);
NTSTATUS AppleMcaI2cReadReg16(PVOID I2cBase, UCHAR Address, USHORT Reg, UCHAR *Value,
                              ULONG Count);

/* ---- AppleMcaAmp.c: the six TAS2764/SN012776 amplifiers ---------------- */

NTSTATUS AppleMcaAmpProbeAll(PNTASI_MCA_ADAPTER Adapter);
NTSTATUS AppleMcaAmpInitAll(PNTASI_MCA_ADAPTER Adapter);
VOID     AppleMcaAmpShutdownAll(PNTASI_MCA_ADAPTER Adapter);

/* ---- AppleMcaMca.c: NCO + MCA cluster bring-up ------------------------- */

NTSTATUS AppleMcaProgramClkMuxes(PNTASI_MCA_ADAPTER Adapter);
NTSTATUS AppleMcaNcoSetRate(PNTASI_MCA_ADAPTER Adapter, ULONG Channel, ULONG64 Rate);
VOID     AppleMcaNcoDisable(PNTASI_MCA_ADAPTER Adapter, ULONG Channel);
NTSTATUS AppleMcaClusterEnableClocks(PNTASI_MCA_ADAPTER Adapter, ULONG Cluster,
                                     ULONG BclkRatio, ULONG SampleRate);
VOID     AppleMcaClusterDisableClocks(PNTASI_MCA_ADAPTER Adapter, ULONG Cluster);
NTSTATUS AppleMcaConfigureSpeakerLink(PNTASI_MCA_ADAPTER Adapter, ULONG SampleRate,
                                      ULONG SampleWidth);

/* ---- AppleMcaDma.c: SIO DART + ADMAC ring plumbing --------------------- */

/*
 * Allocate the contiguous arena and install a TRANSLATING SID-2 domain on the
 * SIO DART.  Fails closed: if the DART cannot be taken (its TCR/TTBR are
 * protected, another owner already has the stream, the geometry is not the
 * T8110 this driver knows, or the arena cannot be allocated), no ring is ever
 * built and no ADMAC channel is ever started.  Bypass is NOT a fallback: a
 * bus master that can reach all of physical memory is precisely what this
 * function exists to avoid.
 */
NTSTATUS AppleMcaDmaStart(PNTASI_MCA_ADAPTER Adapter);
VOID     AppleMcaDmaStop(PNTASI_MCA_ADAPTER Adapter);

/* Carve a ring buffer out of the arena, map it, and initialise the software
 * ring.  `PeriodFrames` and `Periods` come from the caller's policy. */
NTSTATUS AppleMcaDmaSetupCapture(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_CAPTURE Cap,
                                 const struct ntasi_mca_capture_desc *Desc,
                                 ULONG PeriodFrames, ULONG Periods, ULONG SampleRate);

/* Program the MCA receive SERDES + the DMA adapter + the ADMAC channel for a
 * configured capture stream.  Does not start anything. */
NTSTATUS AppleMcaDmaConfigureHardware(PNTASI_MCA_ADAPTER Adapter,
                                      PNTASI_MCA_CAPTURE Cap);

/* Run the pre-start SERDES dance, prime the descriptor ring, start the ADMAC
 * channel, then enable the receive SERDES -- in that order.  Refuses outright
 * for anything but an odd (capture) ADMAC channel. */
NTSTATUS AppleMcaDmaStartCapture(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_CAPTURE Cap);
VOID     AppleMcaDmaStopCapture(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_CAPTURE Cap);

/*
 * Drain the report ring and refill the descriptor ring.  Returns the number of
 * whole periods that completed and, for the first of them, its byte offset in
 * the ring buffer.  Caller holds CaptureLock.
 */
ULONG AppleMcaDmaDrain(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_CAPTURE Cap,
                       ULONG64 *OutFirstOffset);

/* ---- AppleMcaSense.c: the I/V sense capture that arms the supervisor --- */

NTSTATUS AppleMcaSenseStart(PNTASI_MCA_ADAPTER Adapter);
VOID     AppleMcaSenseStop(PNTASI_MCA_ADAPTER Adapter);
/* Called from the capture timer with CaptureLock held. */
VOID     AppleMcaSenseDrainLocked(PNTASI_MCA_ADAPTER Adapter);

/* ---- AppleMcaJack.c: the CS42L84 and the headset microphone ------------ */

NTSTATUS AppleMcaJackStart(PNTASI_MCA_ADAPTER Adapter);
VOID     AppleMcaJackStop(PNTASI_MCA_ADAPTER Adapter);
/* Poll tip/ring sense and re-run headset detection on a change.  PASSIVE. */
VOID     AppleMcaJackPoll(PNTASI_MCA_ADAPTER Adapter);
/* Start/stop the microphone stream (codec + cluster 2 RXB + ADMAC 11). */
NTSTATUS AppleMcaJackStartCapture(PNTASI_MCA_ADAPTER Adapter, ULONG SampleRate,
                                  ULONG SampleWidth);
VOID     AppleMcaJackStopCapture(PNTASI_MCA_ADAPTER Adapter);
/* Called from the capture timer with CaptureLock held. */
VOID     AppleMcaJackDrainLocked(PNTASI_MCA_ADAPTER Adapter);

/* ---- AppleMcaAcx.c: the ACX capture endpoint --------------------------- */

NTSTATUS AppleMcaAcxPrepareDeviceInit(PWDFDEVICE_INIT DeviceInit);
NTSTATUS AppleMcaAcxInitializeDevice(PNTASI_MCA_ADAPTER Adapter);
NTSTATUS AppleMcaAcxCreateCaptureCircuit(PNTASI_MCA_ADAPTER Adapter);
/* Hand one completed microphone period to the ACX stream, if one is running.
 * Called from the capture timer with CaptureLock held. */
VOID     AppleMcaAcxDeliverLocked(PNTASI_MCA_ADAPTER Adapter, const VOID *Frames,
                                  ULONG FrameCount);

/* ---- AppleMcaAudio.c: KMDF plumbing ------------------------------------ */

/* The device context accessor, exported as a function rather than the inline
 * WDF_DECLARE_CONTEXT_TYPE_WITH_NAME helper so that only one translation unit
 * owns the context type's global type-info object. */
PNTASI_MCA_ADAPTER AppleMcaAdapterFromDevice(WDFDEVICE Device);

EVT_WDF_DRIVER_DEVICE_ADD      AppleMcaEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleMcaEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleMcaEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY        AppleMcaEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT         AppleMcaEvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleMcaEvtIoDeviceControl;

#endif /* NTASI_APPLE_MCA_AUDIO_H */
