/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#pragma once

#include "AppleSpiProtocol.h"

#include <stddef.h>
#include <stdint.h>

#define APPLE_SPI_HID_DESCRIPTOR_MAX 512U
#define APPLE_SPI_HID_MESSAGE_MAX 2048U
#define APPLE_SPI_HID_RESPONSE_TIMEOUT_US 1000000ULL

typedef int
(*APPLE_SPI_HID_TRANSFER)(
    void *Context,
    const uint8_t *Transmit,
    uint8_t *Receive,
    size_t Length
    );

typedef void
(*APPLE_SPI_HID_SET_CHIP_SELECT)(
    void *Context,
    int Active
    );

typedef void
(*APPLE_SPI_HID_STALL_US)(
    void *Context,
    uint32_t Microseconds
    );

typedef uint64_t
(*APPLE_SPI_HID_GET_TIME_US)(
    void *Context
    );

typedef int
(*APPLE_SPI_HID_IS_READY)(
    void *Context
    );

typedef struct _APPLE_SPI_HID_TRANSPORT_IO {
    void *Context;
    APPLE_SPI_HID_TRANSFER Transfer;
    APPLE_SPI_HID_SET_CHIP_SELECT SetChipSelect;
    APPLE_SPI_HID_STALL_US StallUs;
    APPLE_SPI_HID_GET_TIME_US GetTimeUs;
    APPLE_SPI_HID_IS_READY IsReady;
} APPLE_SPI_HID_TRANSPORT_IO;

typedef enum _APPLE_SPI_HID_STATUS {
    AppleSpiHidSuccess = 0,
    AppleSpiHidInvalidArgument,
    AppleSpiHidTransferFailed,
    AppleSpiHidWriteStatusInvalid,
    AppleSpiHidTimeout,
    AppleSpiHidPacketInvalid,
    AppleSpiHidMessageInvalid,
    AppleSpiHidUnexpectedResponse,
    AppleSpiHidDeviceUnsupported,
    AppleSpiHidDescriptorTooLarge,
    AppleSpiHidReportTooLarge,
    AppleSpiHidBufferTooSmall
} APPLE_SPI_HID_STATUS;

typedef enum _APPLE_SPI_HID_DISCOVERY_STAGE {
    AppleSpiHidDiscoveryNotStarted = 0,
    AppleSpiHidDiscoveryBootReady,
    AppleSpiHidDiscoveryBootRead,
    AppleSpiHidDiscoveryDeviceInfoRequest,
    AppleSpiHidDiscoveryDeviceInfoParse,
    AppleSpiHidDiscoveryInterfaceInfoRequest,
    AppleSpiHidDiscoveryInterfaceInfoParse,
    AppleSpiHidDiscoveryDescriptorRequest,
    AppleSpiHidDiscoveryDescriptorCopy,
    AppleSpiHidDiscoveryComplete
} APPLE_SPI_HID_DISCOVERY_STAGE;

typedef struct _APPLE_SPI_HID_INTERFACE {
    uint8_t InterfaceNumber;
    uint8_t CountryCode;
    uint16_t MaximumInputReportLength;
    uint16_t MaximumOutputReportLength;
    uint16_t MaximumControlReportLength;
    uint8_t Name[32];
    uint16_t NameLength;
    uint8_t ReportDescriptor[APPLE_SPI_HID_DESCRIPTOR_MAX];
    uint16_t ReportDescriptorLength;
} APPLE_SPI_HID_INTERFACE;

typedef struct _APPLE_SPI_HID_DEVICE {
    APPLE_SPI_HID_TRANSPORT_IO Io;
    uint8_t MessageId;
    uint32_t WriteStatusMismatches;
    APPLE_SPI_HID_DISCOVERY_STAGE DiscoveryStage;
    uint8_t DiscoveryIndex;
    uint32_t RequestsSent;
    uint32_t PacketsRead;
    uint32_t CompleteMessages;
    APPLE_SPI_HID_STATUS ManagementInterfaceStatus;
    uint8_t LastPacketFlags;
    uint8_t LastPacketDevice;
    uint16_t LastPacketLength;
    uint8_t LastMessageFlags;
    uint8_t LastMessagePacketDevice;
    uint8_t LastMessageType;
    uint8_t LastMessageSubtype;
    uint8_t LastMessageDevice;
    uint8_t LastMessageId;
    uint16_t LastMessagePayloadLength;
    uint16_t VendorId;
    uint16_t ProductId;
    uint16_t VersionNumber;
    uint16_t NumberOfDevices;
    uint8_t Vendor[32];
    uint16_t VendorLength;
    uint8_t Product[64];
    uint16_t ProductLength;
    uint8_t Serial[32];
    uint16_t SerialLength;
    APPLE_SPI_HID_INTERFACE Interfaces[3];
    uint8_t MessageBuffer[APPLE_SPI_HID_MESSAGE_MAX];
    APPLE_SPI_REASSEMBLY Reassembly;
} APPLE_SPI_HID_DEVICE;

typedef struct _APPLE_SPI_HID_INPUT_REPORT {
    uint8_t Device;
    const uint8_t *Data;
    uint16_t Length;
} APPLE_SPI_HID_INPUT_REPORT;

void
AppleSpiHidDeviceInitialize(
    APPLE_SPI_HID_DEVICE *Device,
    const APPLE_SPI_HID_TRANSPORT_IO *Io
    );

APPLE_SPI_HID_STATUS
AppleSpiHidReadPacket(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t Packet[APPLE_SPI_PACKET_SIZE],
    APPLE_SPI_PACKET_VIEW *View
    );

APPLE_SPI_HID_STATUS
AppleSpiHidWritePacket(
    APPLE_SPI_HID_DEVICE *Device,
    const uint8_t Packet[APPLE_SPI_PACKET_SIZE]
    );

APPLE_SPI_HID_STATUS
AppleSpiHidDiscover(
    APPLE_SPI_HID_DEVICE *Device
    );

APPLE_SPI_HID_STATUS
AppleSpiHidReadInputReport(
    APPLE_SPI_HID_DEVICE *Device,
    uint64_t TimeoutUs,
    APPLE_SPI_HID_INPUT_REPORT *Report
    );

APPLE_SPI_HID_STATUS
AppleSpiHidSendOutputReport(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t Interface,
    const uint8_t *Report,
    uint16_t ReportLength
    );

APPLE_SPI_HID_STATUS
AppleSpiHidSetFeature(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t Interface,
    uint8_t ReportId,
    const uint8_t *Report,
    uint16_t ReportLength
    );

APPLE_SPI_HID_STATUS
AppleSpiHidGetFeature(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t Interface,
    uint8_t ReportId,
    uint8_t *Report,
    uint16_t ReportCapacity,
    uint16_t *ReportLength
    );
