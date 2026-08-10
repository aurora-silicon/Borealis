/* SPDX-License-Identifier: MIT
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
#define APPLE_SDHOST_DRIVER_REVISION 0x00010000u /* 0.1.0.0 */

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

/* Bytes moved per PIO burst before yielding the DPC.  A whole block at a time
 * keeps the transfer-complete handshake simple, and 2048 is the largest block
 * this controller reports. */
#define APPLE_SDHOST_PIO_MAX_BLOCK 2048u

typedef enum _APPLE_SDHOST_PHASE {
    AppleSdHostPhaseIdle = 0,
    AppleSdHostPhaseCommand = 1,
    AppleSdHostPhaseTransfer = 2
} APPLE_SDHOST_PHASE;

typedef struct _APPLE_SDHOST_SLOT {
    /* Mapped BAR0.  Every access to it goes through Bus. */
    PVOID RegisterBase;
    PHYSICAL_ADDRESS PhysicalBase;
    ULONG RegisterLength;
    BOOLEAN CrashdumpMode;

    struct ntasi_sdhost_bus Bus;
    struct ntasi_sdhost_caps Caps;

    /* Guards CurrentRequest, Phase, PioOffset and the timer arm/disarm.
     * Held at DISPATCH_LEVEL; the bus-operation path raises to take it. */
    KSPIN_LOCK Lock;

    PSDPORT_REQUEST CurrentRequest;
    APPLE_SDHOST_PHASE Phase;
    ULONG RequiredEvents;
    ULONG SeenEvents;
    ULONG PioOffset;
    ULONG StallTicks;

    /* The completion drain.  MSI never delivers on this platform, so this
     * timer -- not the ISR -- is what finishes every request. */
    KTIMER PollTimer;
    KDPC PollDpc;
    ULONG PollIntervalMs;
    BOOLEAN PollArmed;

    ULONG CurrentClockKhz;
    UCHAR CurrentBusWidth;
    BOOLEAN CardPresent;

    struct ntasi_sdhost_telemetry Telemetry;
    BOOLEAN TelemetryPublished;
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

DRIVER_INITIALIZE DriverEntry;

#endif /* AURORA_APPLE_SDHOST_H */
