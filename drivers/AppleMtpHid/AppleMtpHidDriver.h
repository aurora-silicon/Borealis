/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <vhf.h>

#include "AppleMtpBootstrap.h"
#include "AppleMtpHid.h"
#include "AppleMtpStream.h"
#include "AppleMtpTelemetry.h"
#include "../AppleSpiHid/AppleTrackpadPrecision.h"

/*
 * T8142/J813 platform truths, each one measured on this machine after its
 * J414s-inherited assumption proved false (do not "fix" these back):
 *  - the _CRS GSIV 995 is an m1n1-published alias of physical AIC line 1277;
 *    there is no CSRT and no AIC HAL extension on J813
 *  - the MTP DART stream is 0 (J414s used 1)
 *  - there are no GpioIo connections; the J813 IOP never sends a
 *    GPIO_REQUEST init block, so the whole GPIO path is dormant
 *  - Windows ignores _CRS AddressTranslation: the staging window is mapped
 *    at the raw bus address 0x1800000, which m1n1 identity-backs with the
 *    reserved carveout, making CPU and bus addresses the same number
 *  - the last 4 KiB of the staging window is the telemetry page
 *    (AppleMtpTelemetry.h); firmware payloads are capped below it
 */
#define APPLE_MTP_HID_POOL_TAG              'ptMA'
#define APPLE_MTP_HID_DOCKCHANNEL_INDEX     1U
#define APPLE_MTP_HID_FIFO_SIZE             0x800U
#define APPLE_MTP_HID_ENDPOINT_COUNT        4U
#define APPLE_MTP_HID_MAX_REPORT_SIZE       4096U
#define APPLE_MTP_HID_GPIO_CONNECTION_COUNT 2U
#define APPLE_MTP_HID_GPIO_EVENT_SIZE       5U
#define APPLE_MTP_HID_GPIO_FAILURE          UINT32_C(0xe000f00d)
#define APPLE_MTP_HID_GPIO_PULSE_100NS      INT64_C(-100000)
#define APPLE_MTP_HID_DIMENSIONS_TIMEOUT_MS 1000U
#define APPLE_MTP_HID_OPERATION_TIMEOUT_MS_DEFAULT 10000U
#define APPLE_MTP_HID_OPERATION_TIMEOUT_MS_MIN 250U
#define APPLE_MTP_HID_OPERATION_TIMEOUT_MS_MAX 60000U
#define APPLE_MTP_HID_WATCHDOG_PERIOD_MS    100U
/*
 * Synthetic-mode A/B, one mode per boot.  1 selects the contact collection for
 * the whole run by imitating MTConfig's Input Mode = 3; 0 leaves the endpoint
 * in the mouse collection as the control.  Selection happens on the first sweep
 * that has a VHF handle -- see the flip site for why a sweep count is wrong.
 */
#define APPLE_MTP_HID_SYNTHETIC_CONTACT_MODE 1
/*
 * Sweep pass at which synthetic mode presses Shift+F10 on the keyboard
 * endpoint, and (+3) releases it.  Counted from the first sweep that has a VHF
 * handle, ~40 s in, which is comfortably after Setup has painted.
 *
 * PROVEN 2026-08-14: at 400 the guest opens Administrator: cmd.exe at
 * X:\sources>, and with this set to a pass the run never reaches -- the same
 * image otherwise byte for byte -- no prompt appears in any frame.  So the
 * keyboard collection works end to end on the device's own 189-byte
 * descriptor.  Set it out of range to re-run that control.
 */
#define APPLE_MTP_HID_SYNTHETIC_KEY_PASS 400U
/*
 * Stand up a second synthetic endpoint carrying the device's real captured
 * 189-byte keyboard descriptor, so the keyboard collection can be tested end to
 * end.  The trackpad-only synthetic endpoint never could.
 *
 * This boot-looped the guest until the cause was found: a non-MultiTouch
 * endpoint falls past the MultiTouch shortcut in AppleMtpQueueVhfOperation into
 * the DockChannel transport, which has no MMIO in synthetic mode.  Windows
 * queries the keyboard's feature report ID 9 during enumeration, so it hit
 * immediately.  See the SyntheticMode guard there.
 */
#define APPLE_MTP_HID_SYNTHETIC_KEYBOARD_ENDPOINT 1
#define APPLE_MTP_HID_TAP_MAX_TIME_MS_DEFAULT 220U
#define APPLE_MTP_HID_TAP_MAX_DISTANCE_DEFAULT 250U
#define APPLE_MTP_HID_VHF_INSTANCE_ID_CHARS 8U
#define APPLE_MTP_HID_VHF_INSTANCE_ID_BUFFER_CHARS \
    (APPLE_MTP_HID_VHF_INSTANCE_ID_CHARS + 1U)
/*
 * What a VHF child devnode has to name to get a function driver: Microsoft's
 * HID-to-KMDF shim, and the HID setup class.  These are the values hidvhf.inf
 * would write if anything in Setup's WinPE ever ran an INF install; it does
 * not, so AppleMtpSeedVhfChildDevnode writes them directly.
 */
#define APPLE_MTP_HID_VHF_CHILD_SERVICE L"mshidkmdf"
#define APPLE_MTP_HID_HID_CLASS_GUID \
    L"{745a17a0-74d3-11d0-b6fe-00a0c90f57da}"
/*
 * The trackpad's CBOR image, staged next to the driver.  This is per-machine:
 * it is built from that machine's own Multitouch.im4p, and the name has to
 * match what tools/build-j813-mtp-input-winpe.sh installs.  J813 is the M5
 * MacBook Air; the J414s name this used to carry is a different machine's
 * firmware and will not bootload here.
 */
#define APPLE_MTP_HID_FIRMWARE_PATH         \
    L"\\SystemRoot\\System32\\drivers\\tpmtfw-j813.bin"

typedef struct _APPLE_MTP_MMIO {
    PUCHAR Base;
    ULONG Length;
    PHYSICAL_ADDRESS DeviceAddress;
} APPLE_MTP_MMIO, *PAPPLE_MTP_MMIO;

typedef struct _APPLE_MTP_GPIO_CONNECTION {
    BOOLEAN Present;
    ULONG IdLowPart;
    ULONG IdHighPart;
} APPLE_MTP_GPIO_CONNECTION, *PAPPLE_MTP_GPIO_CONNECTION;

typedef struct _APPLE_MTP_GPIO_INTERFACE {
    BOOLEAN Present;
    BOOLEAN Invalid;
    BOOLEAN InitComplete;
    BOOLEAN EventPending;
    UCHAR Interface;
    APPLE_MTP_INTERFACE_KIND InterfaceKind;
    APPLE_MTP_GPIO_REQUIREMENT Requirement;
    WDFIOTARGET Target;
    UCHAR PendingWire[APPLE_MTP_HID_GPIO_EVENT_SIZE];
} APPLE_MTP_GPIO_INTERFACE, *PAPPLE_MTP_GPIO_INTERFACE;

typedef struct _APPLE_MTP_ENDPOINT {
    struct _APPLE_MTP_DEVICE_CONTEXT *Device;
    APPLE_MTP_HID_ENDPOINT_KIND Kind;
    UCHAR Interface;
    BOOLEAN Present;
    BOOLEAN DescriptorComplete;
    BOOLEAN Ready;
    BOOLEAN UsesReportIds;
    BOOLEAN CreatePending;
    BOOLEAN FirmwarePrepared;
    USHORT DescriptorLength;
    UCHAR Descriptor[APPLE_MTP_MAX_HID_DESCRIPTOR_SIZE];
    WCHAR VhfInstanceId[APPLE_MTP_HID_VHF_INSTANCE_ID_BUFFER_CHARS];
    volatile LONG VhfCreateStarted;
    /*
     * Set once this endpoint's VHF child devnode has been given a function
     * driver, or found to already have one.  See AppleMtpSeedVhfChildDevnode.
     */
    BOOLEAN VhfChildSeeded;
    VHFHANDLE Vhf;
    APPLE_MTP_BOOTSTRAP_CONTEXT Bootstrap;
    APPLE_MTP_BOOTSTRAP_COMMAND BootstrapPendingCommand;
    UCHAR BootstrapPendingSequence;
    UCHAR BootstrapPendingReportId;
    ULONGLONG BootstrapDeadline100ns;
    ULONG FirmwareLength;
    APPLE_TRACKPAD_PRECISION_STATE Precision;
    ULONG PrecisionReportsTranslated;
    /* Per-endpoint delivery, so one dead device is distinguishable. */
    ULONG ReportsSubmitted;
    ULONG ReportsDropped;
    BOOLEAN PrecisionDimensionsPending;
    BOOLEAN PrecisionDimensionsComplete;
    UCHAR PrecisionDimensionsSequence;

    VHFOPERATIONHANDLE PendingHandle;
    PHID_XFER_PACKET PendingPacket;
    UCHAR PendingSequence;
    UCHAR PendingReportId;
    APPLE_MTP_REPORT_TYPE PendingReportType;
    APPLE_MTP_REQUEST_TYPE PendingRequestType;
    ULONGLONG PendingDeadline100ns;
} APPLE_MTP_ENDPOINT, *PAPPLE_MTP_ENDPOINT;

typedef struct _APPLE_MTP_DEVICE_CONTEXT {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    WDFWORKITEM EndpointWorkItem;
    WDFTIMER PrecisionDimensionsTimer;
    WDFTIMER OperationTimer;
    APPLE_MTP_MMIO Irq;
    APPLE_MTP_MMIO Config;
    APPLE_MTP_MMIO Data;
    APPLE_MTP_MMIO FirmwareStaging;
    APPLE_MTP_GPIO_CONNECTION
        GpioConnections[APPLE_MTP_HID_GPIO_CONNECTION_COUNT];
    APPLE_MTP_GPIO_INTERFACE GpioInterfaces[APPLE_MTP_MAX_INTERFACES];
    KSPIN_LOCK TransportLock;
    APPLE_MTP_STREAM Stream;
    APPLE_MTP_ENDPOINT Endpoints[APPLE_MTP_HID_ENDPOINT_COUNT];
    UCHAR TxSequence[APPLE_MTP_MAX_INTERFACES];
    UCHAR TxPacket[APPLE_MTP_STREAM_MAX_PACKET_SIZE];
    volatile LONG Active;
    volatile LONG StmReady;
    ULONG InterruptCount;
    ULONG PacketCount;
    ULONG FramingErrors;
    ULONG ReportsSubmitted;
    ULONG ReportsDropped;
    /*
     * Telemetry page in the staging-window tail (see AppleMtpTelemetry.h).
     * NULL whenever the window is absent or too small; every writer checks.
     * TelemetrySeq lives here, not on the page: the page mapping is
     * NonCacheable and interlocked RMW on it is not reliable on ARM64.
     */
    APPLE_MTP_TELEMETRY_PAGE *TelemetryPage;
    ULONG FirmwareStagingCapacity;
    volatile LONG TelemetrySeq;
    /* Claim counter for the raw wire-frame ring, cached for the same reason. */
    volatile LONG RawFrameSeq;
    ULONG D0EntryCount;
    ULONG D0ExitCount;
    ULONG TimeoutSweepHits;
    ULONG WorkItemPasses;
    /* Upstream liveness: see APPLE_MTP_TELEMETRY_PAGE.VhfReadyCallbacks. */
    ULONG VhfReadyCallbacks;
    ULONG VhfUpstreamCalls;
    /* VHF child devnodes this driver had to bind by hand; see the seeder. */
    ULONG VhfChildrenSeeded;
    /* Does a submitted report carry motion?  See the telemetry page. */
    ULONG MouseReportsWithMotion;
    LONG  LastMouseDx;
    LONG  LastMouseDy;
    ULONG LastContactCount;
    /*
     * Synthetic mode: no MTP hardware, VHF exercised on its own.
     *
     * Entered when the device arrives with an empty resource list, which only
     * happens for a root-enumerated instance -- the ACPI device always brings
     * three or four memory windows and an interrupt.  It exists so the Windows
     * half of this driver (descriptor, VhfCreate, report submission) can be
     * run under QEMU, where a virtual mouse proves the HID stack works and the
     * loop is seconds rather than a six-minute hardware boot.
     */
    BOOLEAN SyntheticMode;
    ULONG SyntheticPhase;
    BOOLEAN TapToClickFallback;
    BOOLEAN ButtonDisabled;
    USHORT TapMaxTime100us;
    USHORT TapMaxDistanceRaw;
    ULONG OperationTimeoutMs;
} APPLE_MTP_DEVICE_CONTEXT, *PAPPLE_MTP_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(
    APPLE_MTP_DEVICE_CONTEXT,
    AppleMtpGetDeviceContext
    );

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleMtpEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleMtpEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleMtpEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleMtpEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleMtpEvtD0Exit;
EVT_WDF_TIMER AppleMtpEvtPrecisionDimensionsTimeout;
EVT_WDF_TIMER AppleMtpEvtOperationTimeout;
EVT_WDF_INTERRUPT_ISR AppleMtpEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleMtpEvtInterruptDpc;
EVT_WDF_WORKITEM AppleMtpEvtEndpointWorkItem;
EVT_VHF_READY_FOR_NEXT_READ_REPORT AppleMtpEvtVhfReadyForNextReadReport;
EVT_VHF_ASYNC_OPERATION AppleMtpEvtVhfGetFeature;
EVT_VHF_ASYNC_OPERATION AppleMtpEvtVhfSetFeature;
EVT_VHF_ASYNC_OPERATION AppleMtpEvtVhfWriteReport;
