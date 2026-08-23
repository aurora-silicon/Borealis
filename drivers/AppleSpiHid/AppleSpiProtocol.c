/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Apple SPI-HID packet helpers.
 *
 * Packet layout and CRC use are derived from Asahi Linux
 * drivers/hid/spi-hid/spi-hid-apple-core.c. The CRC implementation matches
 * Linux lib/crc/crc16.c (CRC-16/ARC, polynomial 0x8005, initial value zero).
 */

#include "AppleSpiProtocol.h"

#include <string.h>

#define APPLE_SPI_PACKET_HEADER_SIZE 8U
#define APPLE_SPI_PACKET_CRC_OFFSET 254U

static uint16_t
AppleSpiReadLe16(
    const uint8_t *Data
    )
{
    return (uint16_t)((uint16_t)Data[0] | ((uint16_t)Data[1] << 8));
}

static void
AppleSpiWriteLe16(
    uint8_t *Data,
    uint16_t Value
    )
{
    Data[0] = (uint8_t)Value;
    Data[1] = (uint8_t)(Value >> 8);
}

uint16_t
AppleSpiCrc16(
    uint16_t Seed,
    const uint8_t *Data,
    size_t Length
    )
{
    uint16_t crc = Seed;
    size_t index;

    if (Data == NULL && Length != 0)
        return Seed;

    for (index = 0; index < Length; index++) {
        unsigned int bit;

        crc ^= Data[index];
        for (bit = 0; bit < 8; bit++)
            crc = (crc & 1U) ? (uint16_t)((crc >> 1) ^ 0xa001U)
                             : (uint16_t)(crc >> 1);
    }

    return crc;
}

APPLE_SPI_PROTOCOL_STATUS
AppleSpiValidatePacket(
    const uint8_t Packet[APPLE_SPI_PACKET_SIZE],
    APPLE_SPI_PACKET_VIEW *View
    )
{
    uint16_t length;
    uint16_t offset;
    uint16_t remaining;
    uint16_t expectedCrc;

    if (View == NULL)
        return AppleSpiProtocolInvalidArgument;
    memset(View, 0, sizeof(*View));
    if (Packet == NULL)
        return AppleSpiProtocolInvalidArgument;

    expectedCrc = AppleSpiReadLe16(Packet + APPLE_SPI_PACKET_CRC_OFFSET);
    if (AppleSpiCrc16(0, Packet, APPLE_SPI_PACKET_CRC_OFFSET) != expectedCrc)
        return AppleSpiProtocolInvalidPacketCrc;

    offset = AppleSpiReadLe16(Packet + 2);
    remaining = AppleSpiReadLe16(Packet + 4);
    length = AppleSpiReadLe16(Packet + 6);

    if (length > APPLE_SPI_PACKET_DATA_SIZE)
        return AppleSpiProtocolInvalidPacketLength;

    if ((uint32_t)offset + length + remaining > UINT16_MAX)
        return AppleSpiProtocolInvalidFragment;

    View->Flags = Packet[0];
    View->Device = Packet[1];
    View->Offset = offset;
    View->Remaining = remaining;
    View->Length = length;
    View->Data = Packet + APPLE_SPI_PACKET_HEADER_SIZE;
    return AppleSpiProtocolSuccess;
}

int
AppleSpiPacketIsBootIndication(
    const APPLE_SPI_PACKET_VIEW *View
    )
{
    static const uint8_t bootIndication[4] = { 0xa0, 0x80, 0x00, 0x00 };

    if (View == NULL)
        return 0;

    return View->Flags == APPLE_SPI_PACKET_READ &&
           View->Offset == 0 && View->Remaining == 0 &&
           View->Length == sizeof(bootIndication) &&
           memcmp(View->Data, bootIndication, sizeof(bootIndication)) == 0;
}

void
AppleSpiReassemblyInitialize(
    APPLE_SPI_REASSEMBLY *Reassembly,
    uint8_t *Buffer,
    size_t Capacity
    )
{
    if (Reassembly == NULL)
        return;

    memset(Reassembly, 0, sizeof(*Reassembly));
    Reassembly->Buffer = Buffer;
    Reassembly->Capacity = Capacity;
}

APPLE_SPI_PROTOCOL_STATUS
AppleSpiReassemblyAdd(
    APPLE_SPI_REASSEMBLY *Reassembly,
    const APPLE_SPI_PACKET_VIEW *Packet,
    int *Complete
    )
{
    size_t packetEnd;
    size_t packetTotal;

    if (Reassembly == NULL || Packet == NULL || Complete == NULL ||
        Reassembly->Buffer == NULL)
        return AppleSpiProtocolInvalidArgument;

    *Complete = 0;
    packetEnd = (size_t)Packet->Offset + Packet->Length;
    packetTotal = packetEnd + Packet->Remaining;

    if (Packet->Offset == 0) {
        Reassembly->Active = 0;
        Reassembly->Received = 0;
        Reassembly->Total = 0;

        if (packetTotal > Reassembly->Capacity)
            return AppleSpiProtocolBufferTooSmall;

        Reassembly->Flags = Packet->Flags;
        Reassembly->Device = Packet->Device;
        Reassembly->Total = packetTotal;
        Reassembly->Active = Packet->Remaining != 0;
    } else {
        if (!Reassembly->Active || Packet->Flags != Reassembly->Flags ||
            Packet->Device != Reassembly->Device ||
            Packet->Offset != Reassembly->Received ||
            packetTotal != Reassembly->Total) {
            Reassembly->Active = 0;
            Reassembly->Received = 0;
            Reassembly->Total = 0;
            return AppleSpiProtocolInvalidFragment;
        }
    }

    if (packetEnd > Reassembly->Capacity)
        return AppleSpiProtocolBufferTooSmall;

    if (Packet->Length != 0)
        memcpy(Reassembly->Buffer + Packet->Offset, Packet->Data,
               Packet->Length);
    Reassembly->Received = packetEnd;

    if (Packet->Remaining == 0) {
        *Complete = 1;
        Reassembly->Active = 0;
    }

    return AppleSpiProtocolSuccess;
}

APPLE_SPI_PROTOCOL_STATUS
AppleSpiValidateMessage(
    const uint8_t *Message,
    size_t Length,
    APPLE_SPI_MESSAGE_VIEW *View
    )
{
    uint16_t payloadLength;
    size_t requiredLength;
    uint16_t expectedCrc;

    if (View == NULL)
        return AppleSpiProtocolInvalidArgument;
    memset(View, 0, sizeof(*View));
    if (Message == NULL)
        return AppleSpiProtocolInvalidArgument;

    if (Length < APPLE_SPI_MESSAGE_HEADER_SIZE + APPLE_SPI_MESSAGE_CRC_SIZE)
        return AppleSpiProtocolIncompleteMessage;

    payloadLength = AppleSpiReadLe16(Message + 6);
    requiredLength = APPLE_SPI_MESSAGE_HEADER_SIZE + (size_t)payloadLength +
                     APPLE_SPI_MESSAGE_CRC_SIZE;
    if (requiredLength != Length)
        return AppleSpiProtocolInvalidMessageLength;

    expectedCrc = AppleSpiReadLe16(Message + Length -
                                   APPLE_SPI_MESSAGE_CRC_SIZE);
    if (AppleSpiCrc16(0, Message, Length - APPLE_SPI_MESSAGE_CRC_SIZE) !=
        expectedCrc)
        return AppleSpiProtocolInvalidMessageCrc;

    View->Type = Message[0];
    View->Subtype = Message[1];
    View->Device = Message[2];
    View->Id = Message[3];
    View->ResponseLength = AppleSpiReadLe16(Message + 4);
    View->PayloadLength = payloadLength;
    View->Payload = Message + APPLE_SPI_MESSAGE_HEADER_SIZE;
    return AppleSpiProtocolSuccess;
}

static APPLE_SPI_PROTOCOL_STATUS
AppleSpiReadSlice(
    const uint8_t *Payload,
    size_t PayloadLength,
    size_t DescriptorOffset,
    APPLE_SPI_BYTE_SLICE *Slice
    )
{
    uint16_t offset;
    uint16_t length;

    offset = AppleSpiReadLe16(Payload + DescriptorOffset);
    length = AppleSpiReadLe16(Payload + DescriptorOffset + 2);
    if ((size_t)offset > PayloadLength ||
        (size_t)length > PayloadLength - offset)
        return AppleSpiProtocolInvalidPayload;

    Slice->Data = Payload + offset;
    Slice->Length = length;
    return AppleSpiProtocolSuccess;
}

APPLE_SPI_PROTOCOL_STATUS
AppleSpiParseDeviceInfo(
    const uint8_t *Payload,
    size_t Length,
    APPLE_SPI_DEVICE_INFO_VIEW *View
    )
{
    APPLE_SPI_DEVICE_INFO_VIEW parsed = { 0 };
    APPLE_SPI_PROTOCOL_STATUS status;

    if (View == NULL)
        return AppleSpiProtocolInvalidArgument;
    memset(View, 0, sizeof(*View));
    if (Payload == NULL)
        return AppleSpiProtocolInvalidArgument;
    if (Length < 24)
        return AppleSpiProtocolInvalidPayload;

    parsed.NumberOfDevices = AppleSpiReadLe16(Payload + 4);
    parsed.VendorId = AppleSpiReadLe16(Payload + 6);
    parsed.ProductId = AppleSpiReadLe16(Payload + 8);
    parsed.VersionNumber = AppleSpiReadLe16(Payload + 10);

    status = AppleSpiReadSlice(Payload, Length, 12, &parsed.Vendor);
    if (status != AppleSpiProtocolSuccess)
        return status;
    status = AppleSpiReadSlice(Payload, Length, 16, &parsed.Product);
    if (status != AppleSpiProtocolSuccess)
        return status;
    status = AppleSpiReadSlice(Payload, Length, 20, &parsed.Serial);
    if (status != AppleSpiProtocolSuccess)
        return status;
    *View = parsed;
    return AppleSpiProtocolSuccess;
}

APPLE_SPI_PROTOCOL_STATUS
AppleSpiParseInterfaceInfo(
    const uint8_t *Payload,
    size_t Length,
    APPLE_SPI_INTERFACE_INFO_VIEW *View
    )
{
    APPLE_SPI_INTERFACE_INFO_VIEW parsed = { 0 };
    APPLE_SPI_PROTOCOL_STATUS status;

    if (View == NULL)
        return AppleSpiProtocolInvalidArgument;
    memset(View, 0, sizeof(*View));
    if (Payload == NULL)
        return AppleSpiProtocolInvalidArgument;
    if (Length < 16)
        return AppleSpiProtocolInvalidPayload;

    parsed.InterfaceNumber = Payload[1];
    parsed.CountryCode = Payload[5];
    parsed.MaximumInputReportLength = AppleSpiReadLe16(Payload + 6);
    parsed.MaximumOutputReportLength = AppleSpiReadLe16(Payload + 8);
    parsed.MaximumControlReportLength = AppleSpiReadLe16(Payload + 10);
    status = AppleSpiReadSlice(Payload, Length, 12, &parsed.Name);
    if (status != AppleSpiProtocolSuccess)
        return status;
    *View = parsed;
    return AppleSpiProtocolSuccess;
}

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
    )
{
    uint16_t messageDataLength;
    uint16_t packetDataLength;
    uint8_t *message;

    if (Packet == NULL || (Payload == NULL && PayloadLength != 0))
        return AppleSpiProtocolInvalidArgument;

    if (PayloadLength > APPLE_SPI_PACKET_DATA_SIZE -
                            APPLE_SPI_MESSAGE_HEADER_SIZE -
                            APPLE_SPI_MESSAGE_CRC_SIZE)
        return AppleSpiProtocolInvalidPacketLength;

    messageDataLength = PayloadLength;
    packetDataLength = (uint16_t)(APPLE_SPI_MESSAGE_HEADER_SIZE +
                                  messageDataLength +
                                  APPLE_SPI_MESSAGE_CRC_SIZE);

    memset(Packet, 0, APPLE_SPI_PACKET_SIZE);
    Packet[0] = APPLE_SPI_PACKET_WRITE;
    Packet[1] = Target;
    AppleSpiWriteLe16(Packet + 6, packetDataLength);

    message = Packet + APPLE_SPI_PACKET_HEADER_SIZE;
    message[0] = MessageType;
    message[1] = MessageSubtype;
    message[2] = MessageDevice;
    message[3] = MessageId;
    AppleSpiWriteLe16(message + 4, ResponseLength);
    AppleSpiWriteLe16(message + 6, messageDataLength);
    if (messageDataLength != 0)
        memcpy(message + APPLE_SPI_MESSAGE_HEADER_SIZE, Payload,
               messageDataLength);

    AppleSpiWriteLe16(message + APPLE_SPI_MESSAGE_HEADER_SIZE +
                          messageDataLength,
                      AppleSpiCrc16(0, message,
                                    APPLE_SPI_MESSAGE_HEADER_SIZE +
                                        messageDataLength));
    AppleSpiWriteLe16(Packet + APPLE_SPI_PACKET_CRC_OFFSET,
                      AppleSpiCrc16(0, Packet,
                                    APPLE_SPI_PACKET_CRC_OFFSET));
    return AppleSpiProtocolSuccess;
}
