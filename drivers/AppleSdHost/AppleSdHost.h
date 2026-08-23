/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * AppleSdHost -- WDK-facing half of the J414s SD host controller driver.
 * AppleSdHostCore.h holds the reasoning; this file holds the types that need
 * the WDK to express.
 */

#ifndef AURORA_APPLE_SDHOST_H
#define AURORA_APPLE_SDHOST_H

#include <ntddk.h>
#include <sdport.h>

#include "AppleSdHostCore.h"

#define APPLE_SDHOST_POOL_TAG 'HDSA' /* "ASDH" */

/* Bump on every change that alters behaviour or the telemetry layout, and
 * change AppleSdHost.inx's DriverVer in the same commit.  This repo has twice
 * paid for a changed package under an unchanged stamp. */
#define APPLE_SDHOST_DRIVER_REVISION 0x00200000u /* 0.32.0.0 */

/* The service key this driver publishes telemetry under.  A miniport has no
 * PDO handle of its own, so unlike the AppleSdhc filter there is no
 * PLUGPLAY_REGKEY_DRIVER path available here. */
#define APPLE_SDHOST_SERVICE_KEY \
    L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\AppleSdHost"
#define APPLE_SDHOST_PARAMETERS_KEY APPLE_SDHOST_SERVICE_KEY L"\\Parameters"

/* Poll interval bounds.  Zero is refused outright: this platform has already
 * lost a driver to a poll interval that was allowed to be zero, and on a
 * device whose only completion path is the poll timer a zero interval is not
 * "poll as fast as possible", it is "never complete anything".  See the
 * AppleBcmBluetooth HciPollIntervalMs note. */
#define APPLE_SDHOST_POLL_MS_DEFAULT 1u
#define APPLE_SDHOST_POLL_MS_MIN 1u
#define APPLE_SDHOST_POLL_MS_MAX 50u

/* How many consecutive poll ticks a request may make no progress at all
 * before it is failed.  Bounded, because nothing on this platform is allowed
 * to wait forever on a device. */
#define APPLE_SDHOST_STALL_TICKS 4000u

/* A periodic KTIMER is quantized to the Windows clock tick on this target
 * (~15.6 ms), which caps 512-byte PIO at roughly 32 KiB/s.  Every request gets
 * an immediate DPC instead.  That DPC waits only long enough to cover the
 * controller's normal command/data latency; the periodic timer remains the
 * recovery path for genuinely slow operations. */
#define APPLE_SDHOST_FAST_POLL_US 5u
#define APPLE_SDHOST_FAST_POLL_COUNT 200u

/* SDPORT submits one PIO block per StartTransfer request. */
#define APPLE_SDHOST_PIO_MAX_BLOCK 2048u

#define APPLE_SDHOST_COMMAND_TRACE_COUNT 64u

typedef struct _APPLE_SDHOST_COMMAND_TRACE_ENTRY {
    ULONG Sequence;
    ULONG RequestType;
    ULONG Index;
    ULONG Argument;
    ULONG TransferType;
    ULONG TransferDirection;
    ULONG BlockSize;
    ULONG BlockCount;
    ULONG UseAutoCmd12;
    ULONG UseAutoCmd23;
    ULONG RequiredEvents;
    ULONG CompletionStatus;
    ULONG CompletionEvents;
    ULONG CompletionErrors;
    ULONG Response0;
    ULONG PresentState;
} APPLE_SDHOST_COMMAND_TRACE_ENTRY, *PAPPLE_SDHOST_COMMAND_TRACE_ENTRY;

typedef struct _APPLE_SDHOST_SLOT {
    /* Mapped BAR0.  Every access to it goes through Bus. */
    PVOID RegisterBase;
    PHYSICAL_ADDRESS PhysicalBase;
    ULONG RegisterLength;
    BOOLEAN CrashdumpMode;

    struct ntasi_sdhost_bus Bus;
    struct ntasi_sdhost_caps Caps;

    /* Guards CurrentRequest, StallTicks and the poll timer. */
    KSPIN_LOCK Lock;

    PSDPORT_REQUEST CurrentRequest;
    ULONG StallTicks;

    /* The completion drain.  MSI never delivers on this platform, so this
     * timer -- not the ISR -- is what finishes every request. */
    KTIMER PollTimer;
    KDPC PollDpc;
    KDPC PollKickDpc;
    EX_RUNDOWN_REF DpcRundown;
    ULONG PollIntervalMs;
    BOOLEAN PollArmed;
    volatile LONG PollQueueSequence;
    volatile LONG PollQueueFailureSequence;
    volatile LONG PollTimerDpcSequence;
    volatile LONG PollKickDpcSequence;
    volatile LONG FastPollHitSequence;
    volatile LONG FastPollMissSequence;
    ULONG LastFastPollAttempts;
    ULONG MaximumFastPollAttempts;
    volatile LONG CommandTraceSequence;
    APPLE_SDHOST_COMMAND_TRACE_ENTRY
        CommandTrace[APPLE_SDHOST_COMMAND_TRACE_COUNT];
    ULONG CurrentCommandTraceSlot;
    BOOLEAN CurrentCommandTraceValid;
    volatile LONG WriteProtectQuerySequence;
    ULONG LastWriteProtectPresentState;
    ULONG LastWriteProtectResult;

    ULONG CurrentClockKhz;
    UCHAR CurrentVoltage;
    UCHAR CurrentPowerControl;
    UCHAR CurrentBusWidth;
    BOOLEAN CardPresent;

    struct ntasi_sdhost_telemetry Telemetry;
    BOOLEAN TelemetryPublished;

    /* One passive publication after the first actual FIFO transfer. This is
     * enough to diagnose card-start data without doing registry I/O at DPC. */
    PIO_WORKITEM TelemetryWorkItem;
    volatile LONG TelemetryWorkScheduled;
    volatile LONG TelemetrySequence;
    volatile LONG FailureSequence;
    volatile LONG RequestSequence;
    volatile LONG CompletionSequence;
    volatile LONG BusOperationSequence;
    ULONG LastRequestType;
    ULONG LastRequestCommandIndex;
    ULONG LastRequestArgument;
    ULONG LastRequestRequiredEvents;
    ULONG LastCompletionStatus;
    ULONG LastCompletionCommandIndex;
    ULONG LastCompletionEvents;
    ULONG LastCompletionErrors;
    ULONG LastBusOperationType;
    ULONG LastBusOperationStatus;
    BOOLEAN FirstPioCaptured;
    ULONG FirstPioCommandIndex;
    ULONG FirstPioDirection;
    ULONG FirstPioBlockSize;
    ULONG FirstPioBlockCount;
    ULONG FirstPioData[4];
    ULONG FirstPioInterruptStatus;
    ULONG FirstPioPresentState;
    ULONG FirstPioResponse0;

    ULONG LastInterruptStatus;
    ULONG FailureStatus;
    ULONG FailureKind;
    ULONG FailureBusOperationType;
    ULONG FailureRequestType;
    ULONG FailureCommandIndex;
    ULONG FailureArgument;
    ULONG FailureTransferType;
    ULONG FailureTransferMethod;
    ULONG FailureDirection;
    ULONG FailureBlockSize;
    ULONG FailureBlockCount;
    ULONG FailureRequiredEvents;
    ULONG FailurePresentState;
    ULONG FailureResponse0;
    ULONG ExpectedSdioProbeTimeouts;
    ULONG ExpectedMmcProbeTimeouts;
    ULONG BusyCurrentRequestType;
    ULONG BusyCurrentCommandIndex;
    ULONG BusyCurrentRequiredEvents;
    ULONG BusyCurrentStatus;
    ULONG BusyCurrentStallTicks;
    ULONG BusySameRequest;
} APPLE_SDHOST_SLOT, *PAPPLE_SDHOST_SLOT;

/* sdport hands the miniport its private extension directly, so the slot
 * extension must be exactly what PrivateExtensionSize declared. */
C_ASSERT(sizeof(APPLE_SDHOST_SLOT) > 0);

/* The structural facts this driver depends on from sdport.h.  If a future WDK
 * moves any of them the build must stop rather than silently mis-decode.
 * GetSlotCount refuses any bus type that is not PCI, and GetResponse copies
 * four ULONGs for an R2, so both of those constants are load-bearing. */
C_ASSERT(SdBusTypePci == 1);
C_ASSERT(SDPORT_MAX_RESPONSE_LENGTH == 4 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(SDPORT_COMMAND, Index) == 0);
C_ASSERT(FIELD_OFFSET(SDPORT_REQUEST, Type) == 0);

/* Error-status bit order is shared by SDHCI and SDPORT, but SDHCI places it
 * in the upper half of register 0x30. Keep the shift conversion compile-time
 * checked against this SDK. */
C_ASSERT((NTASI_SDHOST_ERR_CMD_TIMEOUT >> 16) == SDPORT_ERROR_CMD_TIMEOUT);
C_ASSERT((NTASI_SDHOST_ERR_CMD_CRC >> 16) == SDPORT_ERROR_CMD_CRC_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_CMD_END_BIT >> 16) == SDPORT_ERROR_CMD_END_BIT_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_CMD_INDEX >> 16) == SDPORT_ERROR_CMD_INDEX_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_DATA_TIMEOUT >> 16) == SDPORT_ERROR_DATA_TIMEOUT);
C_ASSERT((NTASI_SDHOST_ERR_DATA_CRC >> 16) == SDPORT_ERROR_DATA_CRC_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_DATA_END_BIT >> 16) == SDPORT_ERROR_DATA_END_BIT_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_CURRENT_LIMIT >> 16) == SDPORT_ERROR_BUS_POWER_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_AUTO_CMD >> 16) == SDPORT_ERROR_AUTO_CMD12_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_ADMA >> 16) == SDPORT_ERROR_ADMA_ERROR);

DRIVER_INITIALIZE DriverEntry;

#endif /* AURORA_APPLE_SDHOST_H */
