/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define APPLE_SPI_PACKET_SIZE 256U
#define APPLE_SPI_PACKET_DATA_SIZE 246U
#define APPLE_SPI_MESSAGE_HEADER_SIZE 8U
#define APPLE_SPI_MESSAGE_CRC_SIZE 2U

#define APPLE_SPI_PACKET_READ 0x20U
#define APPLE_SPI_PACKET_WRITE 0x40U

#define APPLE_SPI_DEVICE_MANAGEMENT 0U
#define APPLE_SPI_DEVICE_KEYBOARD 1U
#define APPLE_SPI_DEVICE_TRACKPAD 2U
#define APPLE_SPI_DEVICE_INFO 0xd0U

typedef enum _APPLE_SPI_PROTOCOL_STATUS {
    AppleSpiProtocolSuccess = 0,
    AppleSpiProtocolInvalidArgument,
    AppleSpiProtocolInvalidPacketCrc,
    AppleSpiProtocolInvalidPacketLength,
    AppleSpiProtocolInvalidFragment,
    AppleSpiProtocolBufferTooSmall,
    AppleSpiProtocolIncompleteMessage,
    AppleSpiProtocolInvalidMessageCrc,
    AppleSpiProtocolInvalidMessageLength,
    AppleSpiProtocolInvalidPayload
} APPLE_SPI_PROTOCOL_STATUS;

typedef struct _APPLE_SPI_PACKET_VIEW {
    uint8_t Flags;
    uint8_t Device;
    uint16_t Offset;
    uint16_t Remaining;
    uint16_t Length;
    const uint8_t *Data;
} APPLE_SPI_PACKET_VIEW;

typedef struct _APPLE_SPI_REASSEMBLY {
    uint8_t *Buffer;
    size_t Capacity;
    size_t Received;
    size_t Total;
    uint8_t Flags;
    uint8_t Device;
    int Active;
} APPLE_SPI_REASSEMBLY;

typedef struct _APPLE_SPI_MESSAGE_VIEW {
    uint8_t Type;
    uint8_t Subtype;
    uint8_t Device;
    uint8_t Id;
    uint16_t ResponseLength;
    uint16_t PayloadLength;
    const uint8_t *Payload;
} APPLE_SPI_MESSAGE_VIEW;

typedef struct _APPLE_SPI_BYTE_SLICE {
    const uint8_t *Data;
    uint16_t Length;
} APPLE_SPI_BYTE_SLICE;

typedef struct _APPLE_SPI_DEVICE_INFO_VIEW {
    uint16_t NumberOfDevices;
    uint16_t VendorId;
    uint16_t ProductId;
    uint16_t VersionNumber;
    APPLE_SPI_BYTE_SLICE Vendor;
    APPLE_SPI_BYTE_SLICE Product;
    APPLE_SPI_BYTE_SLICE Serial;
} APPLE_SPI_DEVICE_INFO_VIEW;

typedef struct _APPLE_SPI_INTERFACE_INFO_VIEW {
    uint8_t InterfaceNumber;
    uint8_t CountryCode;
    uint16_t MaximumInputReportLength;
    uint16_t MaximumOutputReportLength;
    uint16_t MaximumControlReportLength;
    APPLE_SPI_BYTE_SLICE Name;
} APPLE_SPI_INTERFACE_INFO_VIEW;

uint16_t
AppleSpiCrc16(
    uint16_t Seed,
    const uint8_t *Data,
    size_t Length
    );

APPLE_SPI_PROTOCOL_STATUS
AppleSpiValidatePacket(
    const uint8_t Packet[APPLE_SPI_PACKET_SIZE],
    APPLE_SPI_PACKET_VIEW *View
    );

int
AppleSpiPacketIsBootIndication(
    const APPLE_SPI_PACKET_VIEW *View
    );

void
AppleSpiReassemblyInitialize(
    APPLE_SPI_REASSEMBLY *Reassembly,
    uint8_t *Buffer,
    size_t Capacity
    );

APPLE_SPI_PROTOCOL_STATUS
AppleSpiReassemblyAdd(
    APPLE_SPI_REASSEMBLY *Reassembly,
    const APPLE_SPI_PACKET_VIEW *Packet,
    int *Complete
    );

APPLE_SPI_PROTOCOL_STATUS
AppleSpiValidateMessage(
    const uint8_t *Message,
    size_t Length,
    APPLE_SPI_MESSAGE_VIEW *View
    );

APPLE_SPI_PROTOCOL_STATUS
AppleSpiParseDeviceInfo(
    const uint8_t *Payload,
    size_t Length,
    APPLE_SPI_DEVICE_INFO_VIEW *View
    );

APPLE_SPI_PROTOCOL_STATUS
AppleSpiParseInterfaceInfo(
    const uint8_t *Payload,
    size_t Length,
    APPLE_SPI_INTERFACE_INFO_VIEW *View
    );

APPLE_SPI_PROTOCOL_STATUS
AppleSpiBuildRequest(
    uint8_t Target,
    uint8_t MessageType,
    uint8_t MessageSubtype,
    uint8_t MessageDevice,
    uint8_t MessageId,
    uint16_t ResponseLength,
    const uint8_t *Payload,
    uint16_t PayloadLength,
    uint8_t Packet[APPLE_SPI_PACKET_SIZE]
    );
