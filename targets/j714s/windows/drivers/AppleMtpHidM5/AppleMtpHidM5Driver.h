/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * AppleMtpHidM5: J714s (M5 Pro, T6050) fork of drivers/AppleMtpHid for the
 * x1n1 hypervisor guest.  Differences from the J414s driver: it boots the
 * MTP RTKit helper itself, maps every DMA buffer through the x1n1 paravirt
 * DART hypercalls, uses the Linux power-method-2 multitouch power sequence
 * (no SMC GPIO), and takes its ASC/mailbox/SRAM windows from ACPI.
 */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <vhf.h>

#include "../AppleMtpHid/AppleMtpBootstrap.h"
#include "../AppleMtpHid/AppleMtpHid.h"
#include "../AppleMtpHid/AppleMtpStream.h"
#include "../AppleSpiHid/AppleTrackpadPrecision.h"
#include "AppleMtpCoproc.h"
#include "AppleX1n1Iommu.h"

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
#define APPLE_MTP_HID_TAP_MAX_TIME_MS_DEFAULT 220U
#define APPLE_MTP_HID_TAP_MAX_DISTANCE_DEFAULT 250U
#define APPLE_MTP_HID_VHF_INSTANCE_ID_CHARS 8U
#define APPLE_MTP_HID_VHF_INSTANCE_ID_BUFFER_CHARS \
    (APPLE_MTP_HID_VHF_INSTANCE_ID_CHARS + 1U)
#define APPLE_MTP_HID_FIRMWARE_PATH         \
    L"\\SystemRoot\\System32\\drivers\\tpmtfw-j714s.bin"
/* J714s pinned defaults (overridable from the service Parameters key):
 * ADT /arm-io/dart-mtp dart-id 3, stream 0 (x1n1 Linux DTS iommus = <dart 0>),
 * DVA aperture 0x100_0000_4000 + 0xffff0000 (apple,dma-range). */
#define APPLE_MTP_HID_M5_DART_ID_DEFAULT    3U
#define APPLE_MTP_HID_M5_DART_SID_DEFAULT   0U
#define APPLE_MTP_HID_M5_IOVA_BASE_DEFAULT  0x10000004000ULL
#define APPLE_MTP_HID_M5_IOVA_SIZE_DEFAULT  0xffff0000ULL
/* Power-method 2 (Linux DCHID_POWER_METHOD_2) will/has-changed pair. */
#define APPLE_MTP_HID_PM2_COMMAND_SIZE      9U
#define APPLE_MTP_HID_PM2_ON_DELAY_MS       50U

typedef struct _APPLE_MTP_MMIO {
    PUCHAR Base;
    ULONG Length;
    PHYSICAL_ADDRESS DeviceAddress;
} APPLE_MTP_MMIO, *PAPPLE_MTP_MMIO;

typedef struct _APPLE_MTP_GPIO_INTERFACE {
    BOOLEAN Present;
    BOOLEAN Invalid;
    BOOLEAN InitComplete;
    BOOLEAN EventPending;
    UCHAR Interface;
    APPLE_MTP_INTERFACE_KIND InterfaceKind;
    APPLE_MTP_GPIO_REQUIREMENT Requirement;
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
    VHFHANDLE Vhf;
    APPLE_MTP_BOOTSTRAP_CONTEXT Bootstrap;
    APPLE_MTP_BOOTSTRAP_COMMAND BootstrapPendingCommand;
    UCHAR BootstrapPendingSequence;
    UCHAR BootstrapPendingReportId;
    ULONGLONG BootstrapDeadline100ns;
    ULONG FirmwareLength;
    /* Power-method 2: 0 = will-change sent/pending, 1 = has-changed. */
    UCHAR Pm2Phase;
    BOOLEAN Pm2SecondPhaseDue;
    ULONGLONG Pm2DelayUntil100ns;
    APPLE_TRACKPAD_PRECISION_STATE Precision;
    ULONG PrecisionReportsTranslated;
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
    BOOLEAN ReservedFormerVhfChildSeeded;
} APPLE_MTP_ENDPOINT, *PAPPLE_MTP_ENDPOINT;

typedef struct _APPLE_MTP_DEVICE_CONTEXT {
    BOOLEAN ReservedFormerWinPeVhfBinding;
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    WDFWORKITEM EndpointWorkItem;
    WDFTIMER PrecisionDimensionsTimer;
    WDFTIMER OperationTimer;
    APPLE_MTP_MMIO Irq;
    APPLE_MTP_MMIO Config;
    APPLE_MTP_MMIO Data;
    APPLE_MTP_MMIO Asc;        /* MTP coprocessor CPU control */
    APPLE_MTP_MMIO Mbox;       /* MTP ASC mailbox */
    APPLE_MTP_MMIO Sram;       /* optional firmware SRAM window */
    APPLE_X1N1_DMA_BUFFER FirmwareDma;
    APPLE_X1N1_DART Dart;
    APPLE_MTP_COPROC Coproc;
    volatile LONG CoprocState; /* 0 pending, 1 booted, -1 failed */
    ULONG CoprocAttempts;
    ULONG DartId;
    ULONG DartSid;
    ULONGLONG IovaBase;
    ULONGLONG IovaSize;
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
EVT_VHF_ASYNC_OPERATION AppleMtpEvtVhfGetFeature;
EVT_VHF_ASYNC_OPERATION AppleMtpEvtVhfSetFeature;
EVT_VHF_ASYNC_OPERATION AppleMtpEvtVhfWriteReport;
