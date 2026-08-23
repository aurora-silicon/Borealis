/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#include "../AppleSpiProtocol.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
WriteLe16(
    uint8_t *Data,
    uint16_t Value
    )
{
    Data[0] = (uint8_t)Value;
    Data[1] = (uint8_t)(Value >> 8);
}

static void
TestCrcKnownVector(void)
{
    static const uint8_t vector[] = "123456789";

    assert(AppleSpiCrc16(0, vector, sizeof(vector) - 1) == 0xbb3d);
}

static void
TestBootPacket(void)
{
    uint8_t packet[APPLE_SPI_PACKET_SIZE] = { 0 };
    APPLE_SPI_PACKET_VIEW empty = { 0 };
    APPLE_SPI_PACKET_VIEW view;

    packet[0] = APPLE_SPI_PACKET_READ;
    packet[1] = APPLE_SPI_DEVICE_MANAGEMENT;
    WriteLe16(packet + 6, 4);
    packet[8] = 0xa0;
    packet[9] = 0x80;
    WriteLe16(packet + 254, AppleSpiCrc16(0, packet, 254));

    assert(AppleSpiValidatePacket(packet, &view) == AppleSpiProtocolSuccess);
    assert(AppleSpiPacketIsBootIndication(&view));

    /* j316s reports the boot payload on the device-info channel. */
    packet[1] = APPLE_SPI_DEVICE_INFO;
    WriteLe16(packet + 254, AppleSpiCrc16(0, packet, 254));
    assert(AppleSpiValidatePacket(packet, &view) == AppleSpiProtocolSuccess);
    assert(AppleSpiPacketIsBootIndication(&view));

    packet[8] ^= 1;
    assert(AppleSpiValidatePacket(packet, &view) ==
           AppleSpiProtocolInvalidPacketCrc);
    assert(memcmp(&view, &empty, sizeof(view)) == 0);
}

static void
TestDeviceInfoRequest(void)
{
    uint8_t packet[APPLE_SPI_PACKET_SIZE];
    APPLE_SPI_PACKET_VIEW view;
    APPLE_SPI_MESSAGE_VIEW message;
    uint16_t innerCrc;

    assert(AppleSpiBuildRequest(APPLE_SPI_DEVICE_INFO, 0x20, 0x01,
                                APPLE_SPI_DEVICE_INFO, 7, 0x40, NULL, 0,
                                packet) == AppleSpiProtocolSuccess);
    assert(AppleSpiValidatePacket(packet, &view) == AppleSpiProtocolSuccess);
    assert(view.Flags == APPLE_SPI_PACKET_WRITE);
    assert(view.Device == APPLE_SPI_DEVICE_INFO);
    assert(view.Length == 10);
    assert(view.Data[0] == 0x20);
    assert(view.Data[1] == 0x01);
    assert(view.Data[2] == APPLE_SPI_DEVICE_INFO);
    assert(view.Data[3] == 7);
    assert(view.Data[4] == 0x40 && view.Data[5] == 0);
    assert(view.Data[6] == 0 && view.Data[7] == 0);

    innerCrc = AppleSpiCrc16(0, view.Data, APPLE_SPI_MESSAGE_HEADER_SIZE);
    assert(view.Data[8] == (uint8_t)innerCrc);
    assert(view.Data[9] == (uint8_t)(innerCrc >> 8));
    assert(AppleSpiValidateMessage(view.Data, view.Length, &message) ==
           AppleSpiProtocolSuccess);
    assert(message.Type == 0x20 && message.Subtype == 0x01);
    assert(message.Device == APPLE_SPI_DEVICE_INFO && message.Id == 7);
    assert(message.ResponseLength == 0x40 && message.PayloadLength == 0);
}

static void
TestLengthRejection(void)
{
    uint8_t packet[APPLE_SPI_PACKET_SIZE] = { 0 };
    APPLE_SPI_PACKET_VIEW view;

    WriteLe16(packet + 6, APPLE_SPI_PACKET_DATA_SIZE + 1);
    WriteLe16(packet + 254, AppleSpiCrc16(0, packet, 254));
    assert(AppleSpiValidatePacket(packet, &view) ==
           AppleSpiProtocolInvalidPacketLength);
}

static void
TestFragmentReassembly(void)
{
    uint8_t storage[600];
    uint8_t firstData[246];
    uint8_t secondData[246];
    uint8_t thirdData[108];
    APPLE_SPI_REASSEMBLY reassembly;
    APPLE_SPI_PACKET_VIEW packet;
    int complete;
    size_t index;

    for (index = 0; index < sizeof(storage); index++)
        storage[index] = (uint8_t)index;
    memcpy(firstData, storage, sizeof(firstData));
    memcpy(secondData, storage + sizeof(firstData), sizeof(secondData));
    memcpy(thirdData, storage + sizeof(firstData) + sizeof(secondData),
           sizeof(thirdData));
    memset(storage, 0, sizeof(storage));

    AppleSpiReassemblyInitialize(&reassembly, storage, sizeof(storage));
    packet.Flags = APPLE_SPI_PACKET_WRITE;
    packet.Device = APPLE_SPI_DEVICE_INFO;
    packet.Offset = 0;
    packet.Remaining = 354;
    packet.Length = sizeof(firstData);
    packet.Data = firstData;
    assert(AppleSpiReassemblyAdd(&reassembly, &packet, &complete) ==
           AppleSpiProtocolSuccess);
    assert(!complete && reassembly.Active && reassembly.Received == 246);

    packet.Offset = 246;
    packet.Remaining = 108;
    packet.Length = sizeof(secondData);
    packet.Data = secondData;
    assert(AppleSpiReassemblyAdd(&reassembly, &packet, &complete) ==
           AppleSpiProtocolSuccess);
    assert(!complete && reassembly.Received == 492);

    packet.Offset = 492;
    packet.Remaining = 0;
    packet.Length = sizeof(thirdData);
    packet.Data = thirdData;
    assert(AppleSpiReassemblyAdd(&reassembly, &packet, &complete) ==
           AppleSpiProtocolSuccess);
    assert(complete && !reassembly.Active && reassembly.Received == 600);
    for (index = 0; index < sizeof(storage); index++)
        assert(storage[index] == (uint8_t)index);
}

static void
TestFragmentRejection(void)
{
    uint8_t storage[32] = { 0 };
    uint8_t data[16] = { 0 };
    APPLE_SPI_REASSEMBLY reassembly;
    APPLE_SPI_PACKET_VIEW packet = {
        APPLE_SPI_PACKET_READ, APPLE_SPI_DEVICE_TRACKPAD, 0, 16, 16, data
    };
    int complete;

    AppleSpiReassemblyInitialize(&reassembly, storage, sizeof(storage));
    assert(AppleSpiReassemblyAdd(&reassembly, &packet, &complete) ==
           AppleSpiProtocolSuccess);
    packet.Offset = 15;
    packet.Remaining = 0;
    assert(AppleSpiReassemblyAdd(&reassembly, &packet, &complete) ==
           AppleSpiProtocolInvalidFragment);

    AppleSpiReassemblyInitialize(&reassembly, storage, sizeof(storage));
    packet.Offset = 0;
    packet.Remaining = 17;
    assert(AppleSpiReassemblyAdd(&reassembly, &packet, &complete) ==
           AppleSpiProtocolBufferTooSmall);
}

static void
TestMessageRejection(void)
{
    uint8_t packet[APPLE_SPI_PACKET_SIZE];
    APPLE_SPI_MESSAGE_VIEW empty = { 0 };
    APPLE_SPI_PACKET_VIEW packetView;
    APPLE_SPI_MESSAGE_VIEW messageView;

    assert(AppleSpiBuildRequest(APPLE_SPI_DEVICE_INFO, 0x20, 0x02, 1, 4,
                                32, NULL, 0, packet) ==
           AppleSpiProtocolSuccess);
    assert(AppleSpiValidatePacket(packet, &packetView) ==
           AppleSpiProtocolSuccess);

    packet[8] ^= 1;
    assert(AppleSpiValidateMessage(packetView.Data, packetView.Length,
                                   &messageView) ==
           AppleSpiProtocolInvalidMessageCrc);
    assert(memcmp(&messageView, &empty, sizeof(messageView)) == 0);
    packet[8] ^= 1;
    packet[14] = 1;
    assert(AppleSpiValidateMessage(packetView.Data, packetView.Length,
                                   &messageView) ==
           AppleSpiProtocolInvalidMessageLength);
}

static void
TestDeviceInfoParsing(void)
{
    uint8_t payload[40] = { 0 };
    APPLE_SPI_DEVICE_INFO_VIEW empty = { 0 };
    APPLE_SPI_DEVICE_INFO_VIEW view;

    WriteLe16(payload + 4, 3);
    WriteLe16(payload + 6, 0x05ac);
    WriteLe16(payload + 8, 0x1234);
    WriteLe16(payload + 10, 0x0201);
    WriteLe16(payload + 12, 24);
    WriteLe16(payload + 14, 5);
    WriteLe16(payload + 16, 29);
    WriteLe16(payload + 18, 8);
    WriteLe16(payload + 20, 37);
    WriteLe16(payload + 22, 3);
    memcpy(payload + 24, "AppleTrackpadSN1", 16);

    assert(AppleSpiParseDeviceInfo(payload, sizeof(payload), &view) ==
           AppleSpiProtocolSuccess);
    assert(view.NumberOfDevices == 3 && view.VendorId == 0x05ac);
    assert(view.ProductId == 0x1234 && view.VersionNumber == 0x0201);
    assert(view.Vendor.Length == 5 &&
           memcmp(view.Vendor.Data, "Apple", 5) == 0);
    assert(view.Product.Length == 8 &&
           memcmp(view.Product.Data, "Trackpad", 8) == 0);
    assert(view.Serial.Length == 3 &&
           memcmp(view.Serial.Data, "SN1", 3) == 0);

    WriteLe16(payload + 22, 4);
    assert(AppleSpiParseDeviceInfo(payload, sizeof(payload), &view) ==
           AppleSpiProtocolInvalidPayload);
    assert(memcmp(&view, &empty, sizeof(view)) == 0);
}

static void
TestInterfaceInfoParsing(void)
{
    uint8_t payload[24] = { 0 };
    APPLE_SPI_INTERFACE_INFO_VIEW empty = { 0 };
    APPLE_SPI_INTERFACE_INFO_VIEW view;

    payload[1] = APPLE_SPI_DEVICE_KEYBOARD;
    payload[5] = 13;
    WriteLe16(payload + 6, 64);
    WriteLe16(payload + 8, 8);
    WriteLe16(payload + 10, 32);
    WriteLe16(payload + 12, 16);
    WriteLe16(payload + 14, 8);
    memcpy(payload + 16, "Keyboard", 8);

    assert(AppleSpiParseInterfaceInfo(payload, sizeof(payload), &view) ==
           AppleSpiProtocolSuccess);
    assert(view.InterfaceNumber == APPLE_SPI_DEVICE_KEYBOARD);
    assert(view.CountryCode == 13);
    assert(view.MaximumInputReportLength == 64);
    assert(view.MaximumOutputReportLength == 8);
    assert(view.MaximumControlReportLength == 32);
    assert(view.Name.Length == 8 &&
           memcmp(view.Name.Data, "Keyboard", 8) == 0);

    memset(&view, 0xa5, sizeof(view));
    assert(AppleSpiParseInterfaceInfo(payload, 15, &view) ==
           AppleSpiProtocolInvalidPayload);
    assert(memcmp(&view, &empty, sizeof(view)) == 0);
}

int
main(void)
{
    TestCrcKnownVector();
    TestBootPacket();
    TestDeviceInfoRequest();
    TestLengthRejection();
    TestFragmentReassembly();
    TestFragmentRejection();
    TestMessageRejection();
    TestDeviceInfoParsing();
    TestInterfaceInfoParsing();
    puts("AppleSpiProtocol tests passed");
    return 0;
}
