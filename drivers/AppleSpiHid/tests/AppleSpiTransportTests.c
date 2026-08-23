/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#include "../AppleSpiTransport.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define FAKE_QUEUE_DEPTH 16U

typedef struct _FAKE_TRANSPORT {
    uint8_t Queue[FAKE_QUEUE_DEPTH][APPLE_SPI_PACKET_SIZE];
    size_t QueueHead;
    size_t QueueCount;
    uint64_t TimeUs;
    unsigned int ChipSelectActive;
    unsigned int ChipSelectAssertions;
    unsigned int Requests;
    uint8_t LastTarget;
    uint8_t LastType;
    uint8_t LastSubtype;
    uint8_t LastPayload[32];
    uint16_t LastPayloadLength;
    int BadWriteStatus;
    int InjectUnrelatedResponse;
    int DropResponses;
    int DropManagementInfo;
} FAKE_TRANSPORT;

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
QueuePacket(
    FAKE_TRANSPORT *Fake,
    const uint8_t Packet[APPLE_SPI_PACKET_SIZE]
    )
{
    size_t index = (Fake->QueueHead + Fake->QueueCount) % FAKE_QUEUE_DEPTH;

    assert(Fake->QueueCount < FAKE_QUEUE_DEPTH);
    memcpy(Fake->Queue[index], Packet, APPLE_SPI_PACKET_SIZE);
    Fake->QueueCount++;
}

static void
QueueBootPacket(
    FAKE_TRANSPORT *Fake
    )
{
    uint8_t packet[APPLE_SPI_PACKET_SIZE] = { 0 };

    packet[0] = APPLE_SPI_PACKET_READ;
    packet[1] = APPLE_SPI_DEVICE_MANAGEMENT;
    WriteLe16(packet + 6, 4);
    packet[8] = 0xa0;
    packet[9] = 0x80;
    WriteLe16(packet + 254, AppleSpiCrc16(0, packet, 254));
    QueuePacket(Fake, packet);
}

static void
QueueInputReport(
    FAKE_TRANSPORT *Fake,
    uint8_t Device,
    const uint8_t *Report,
    uint16_t ReportLength
    )
{
    uint8_t packet[APPLE_SPI_PACKET_SIZE];

    assert(AppleSpiBuildRequest(Device, 0x10, Device, 0, 0, 0, Report,
                                ReportLength, packet) ==
           AppleSpiProtocolSuccess);
    packet[0] = APPLE_SPI_PACKET_READ;
    WriteLe16(packet + 254, AppleSpiCrc16(0, packet, 254));
    QueuePacket(Fake, packet);
}

static void
BuildDeviceInfo(
    uint8_t Payload[40]
    )
{
    memset(Payload, 0, 40);
    WriteLe16(Payload + 4, 3);
    WriteLe16(Payload + 6, 0x05ac);
    WriteLe16(Payload + 8, 0x1234);
    WriteLe16(Payload + 10, 0x0201);
    WriteLe16(Payload + 12, 24);
    WriteLe16(Payload + 14, 5);
    WriteLe16(Payload + 16, 29);
    WriteLe16(Payload + 18, 8);
    WriteLe16(Payload + 20, 37);
    WriteLe16(Payload + 22, 3);
    memcpy(Payload + 24, "AppleTrackpadSN1", 16);
}

static size_t
BuildInterfaceInfo(
    uint8_t Interface,
    uint8_t Payload[32]
    )
{
    static const char *const names[3] = {
        "Management", "Keyboard", "Trackpad"
    };
    size_t nameLength = strlen(names[Interface]);

    memset(Payload, 0, 32);
    Payload[1] = Interface;
    Payload[5] = Interface == APPLE_SPI_DEVICE_KEYBOARD ? 13 : 0;
    WriteLe16(Payload + 6, Interface == APPLE_SPI_DEVICE_TRACKPAD ? 512 : 64);
    WriteLe16(Payload + 8, 16);
    WriteLe16(Payload + 10, 64);
    WriteLe16(Payload + 12, 16);
    WriteLe16(Payload + 14, (uint16_t)nameLength);
    memcpy(Payload + 16, names[Interface], nameLength);
    return 16 + nameLength;
}

static void
QueueResponseForRequest(
    FAKE_TRANSPORT *Fake,
    const uint8_t Request[APPLE_SPI_PACKET_SIZE]
    )
{
    APPLE_SPI_PACKET_VIEW packetView;
    APPLE_SPI_MESSAGE_VIEW messageView;
    uint8_t response[APPLE_SPI_PACKET_SIZE];
    uint8_t payload[64];
    const uint8_t *payloadPointer = payload;
    size_t payloadLength;

    assert(AppleSpiValidatePacket(Request, &packetView) ==
           AppleSpiProtocolSuccess);
    assert(AppleSpiValidateMessage(packetView.Data, packetView.Length,
                                   &messageView) ==
           AppleSpiProtocolSuccess);
    Fake->LastTarget = packetView.Device;
    Fake->LastType = messageView.Type;
    Fake->LastSubtype = messageView.Subtype;
    Fake->LastPayloadLength = messageView.PayloadLength;
    if (messageView.PayloadLength <= sizeof(Fake->LastPayload))
        memcpy(Fake->LastPayload, messageView.Payload,
               messageView.PayloadLength);
    Fake->Requests++;

    if (Fake->DropResponses)
        return;
    if (Fake->DropManagementInfo && messageView.Type == 0x20 &&
        messageView.Subtype == 0x02 &&
        messageView.Device == APPLE_SPI_DEVICE_MANAGEMENT)
        return;

    if (messageView.Type == 0x32) {
        static const uint8_t feature[] = { 2, 0xaa, 0xbb };

        if (Fake->InjectUnrelatedResponse) {
            uint8_t unrelatedTarget =
                packetView.Device == APPLE_SPI_DEVICE_KEYBOARD
                    ? APPLE_SPI_DEVICE_TRACKPAD
                    : APPLE_SPI_DEVICE_KEYBOARD;

            assert(AppleSpiBuildRequest(unrelatedTarget, 0x32,
                                        messageView.Subtype, 0,
                                        messageView.Id,
                                        messageView.ResponseLength, feature,
                                        sizeof(feature), response) ==
                   AppleSpiProtocolSuccess);
            QueuePacket(Fake, response);
        }
        assert(AppleSpiBuildRequest(packetView.Device, 0x32,
                                    messageView.Subtype, 0, messageView.Id,
                                    messageView.ResponseLength, feature,
                                    sizeof(feature), response) ==
               AppleSpiProtocolSuccess);
        QueuePacket(Fake, response);
        return;
    }

    if (messageView.Type != 0x20)
        return;

    if (messageView.Subtype == 0x01) {
        BuildDeviceInfo(payload);
        payloadLength = 40;
    } else if (messageView.Subtype == 0x02) {
        payloadLength = BuildInterfaceInfo(messageView.Device, payload);
    } else {
        static const uint8_t keyboardDescriptor[] = {
            0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0xc0
        };
        static const uint8_t trackpadDescriptor[] = {
            0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0xc0
        };

        assert(messageView.Subtype == 0x10);
        payloadPointer = messageView.Device == APPLE_SPI_DEVICE_KEYBOARD
                             ? keyboardDescriptor
                             : trackpadDescriptor;
        payloadLength = sizeof(keyboardDescriptor);
    }

    if (Fake->InjectUnrelatedResponse) {
        assert(AppleSpiBuildRequest(APPLE_SPI_DEVICE_MANAGEMENT, 0x20,
                                    messageView.Subtype, messageView.Device,
                                    messageView.Id,
                                    messageView.ResponseLength,
                                    payloadPointer, (uint16_t)payloadLength,
                                    response) == AppleSpiProtocolSuccess);
        QueuePacket(Fake, response);
    }
    assert(AppleSpiBuildRequest(APPLE_SPI_DEVICE_INFO, 0x20,
                                messageView.Subtype, messageView.Device,
                                messageView.Id, messageView.ResponseLength,
                                payloadPointer, (uint16_t)payloadLength,
                                response) == AppleSpiProtocolSuccess);
    QueuePacket(Fake, response);
}

static int
FakeTransfer(
    void *Context,
    const uint8_t *Transmit,
    uint8_t *Receive,
    size_t Length
    )
{
    FAKE_TRANSPORT *fake = Context;

    assert(fake->ChipSelectActive);
    if (Transmit != NULL) {
        assert(Receive == NULL && Length == APPLE_SPI_PACKET_SIZE);
        QueueResponseForRequest(fake, Transmit);
        return 0;
    }

    assert(Receive != NULL);
    if (Length == 4) {
        static const uint8_t goodStatus[4] = { 0xac, 0x27, 0x68, 0xd5 };

        memcpy(Receive, goodStatus, sizeof(goodStatus));
        if (fake->BadWriteStatus)
            Receive[0] ^= 1;
        return 0;
    }

    assert(Length == APPLE_SPI_PACKET_SIZE && fake->QueueCount != 0);
    memcpy(Receive, fake->Queue[fake->QueueHead], APPLE_SPI_PACKET_SIZE);
    fake->QueueHead = (fake->QueueHead + 1) % FAKE_QUEUE_DEPTH;
    fake->QueueCount--;
    return 0;
}

static void
FakeSetChipSelect(
    void *Context,
    int Active
    )
{
    FAKE_TRANSPORT *fake = Context;

    fake->ChipSelectActive = Active != 0;
    if (Active)
        fake->ChipSelectAssertions++;
}

static void
FakeStallUs(
    void *Context,
    uint32_t Microseconds
    )
{
    FAKE_TRANSPORT *fake = Context;

    fake->TimeUs += Microseconds;
}

static uint64_t
FakeGetTimeUs(
    void *Context
    )
{
    FAKE_TRANSPORT *fake = Context;

    return fake->TimeUs;
}

static int
FakeIsReady(
    void *Context
    )
{
    FAKE_TRANSPORT *fake = Context;

    return fake->QueueCount != 0;
}

static APPLE_SPI_HID_TRANSPORT_IO
MakeIo(
    FAKE_TRANSPORT *Fake
    )
{
    APPLE_SPI_HID_TRANSPORT_IO io = {
        Fake, FakeTransfer, FakeSetChipSelect, FakeStallUs, FakeGetTimeUs,
        FakeIsReady
    };

    return io;
}

static void
TestDiscovery(void)
{
    FAKE_TRANSPORT fake = { 0 };
    APPLE_SPI_HID_TRANSPORT_IO io = MakeIo(&fake);
    APPLE_SPI_HID_DEVICE device;

    QueueBootPacket(&fake);
    AppleSpiHidDeviceInitialize(&device, &io);
    assert(AppleSpiHidDiscover(&device) == AppleSpiHidSuccess);
    assert(device.NumberOfDevices == 3);
    assert(device.VendorId == 0x05ac && device.ProductId == 0x1234);
    assert(device.VersionNumber == 0x0201);
    assert(device.VendorLength == 5 &&
           memcmp(device.Vendor, "Apple", 5) == 0);
    assert(device.ProductLength == 8 &&
           memcmp(device.Product, "Trackpad", 8) == 0);
    assert(device.SerialLength == 3 &&
           memcmp(device.Serial, "SN1", 3) == 0);
    assert(device.Interfaces[1].NameLength == 8 &&
           memcmp(device.Interfaces[1].Name, "Keyboard", 8) == 0);
    assert(device.Interfaces[2].MaximumInputReportLength == 512);
    assert(device.Interfaces[1].ReportDescriptorLength == 7);
    assert(device.Interfaces[2].ReportDescriptorLength == 7);
    assert(fake.Requests == 6);
    assert(device.RequestsSent == 6);
    assert(device.PacketsRead == 7);
    assert(device.CompleteMessages == 6);
    assert(device.DiscoveryStage == AppleSpiHidDiscoveryComplete);
    assert(fake.QueueCount == 0 && !fake.ChipSelectActive);
    assert(fake.ChipSelectAssertions == 13);
}

static void
TestBootTimeout(void)
{
    FAKE_TRANSPORT fake = { 0 };
    APPLE_SPI_HID_TRANSPORT_IO io = MakeIo(&fake);
    APPLE_SPI_HID_DEVICE device;

    AppleSpiHidDeviceInitialize(&device, &io);
    assert(AppleSpiHidDiscover(&device) == AppleSpiHidTimeout);
    assert(device.DiscoveryStage == AppleSpiHidDiscoveryBootReady);
    assert(device.RequestsSent == 0 && device.PacketsRead == 0);
    assert(fake.TimeUs == APPLE_SPI_HID_RESPONSE_TIMEOUT_US);
}

static void
TestDeviceInfoTimeoutTelemetry(void)
{
    FAKE_TRANSPORT fake = { 0 };
    APPLE_SPI_HID_TRANSPORT_IO io = MakeIo(&fake);
    APPLE_SPI_HID_DEVICE device;

    QueueBootPacket(&fake);
    fake.DropResponses = 1;
    AppleSpiHidDeviceInitialize(&device, &io);
    assert(AppleSpiHidDiscover(&device) == AppleSpiHidTimeout);
    assert(device.DiscoveryStage == AppleSpiHidDiscoveryDeviceInfoRequest);
    assert(device.DiscoveryIndex == 0);
    assert(device.RequestsSent == 1 && device.PacketsRead == 1);
    assert(device.CompleteMessages == 0);
    assert(device.LastPacketFlags == APPLE_SPI_PACKET_READ);
    assert(device.LastPacketDevice == APPLE_SPI_DEVICE_MANAGEMENT);
}

static void
TestManagementInfoTimeoutIsNonFatal(void)
{
    FAKE_TRANSPORT fake = { 0 };
    APPLE_SPI_HID_TRANSPORT_IO io = MakeIo(&fake);
    APPLE_SPI_HID_DEVICE device;

    fake.DropManagementInfo = 1;
    QueueBootPacket(&fake);
    AppleSpiHidDeviceInitialize(&device, &io);
    assert(AppleSpiHidDiscover(&device) == AppleSpiHidSuccess);
    assert(device.ManagementInterfaceStatus == AppleSpiHidTimeout);
    assert(device.DiscoveryStage == AppleSpiHidDiscoveryComplete);
    assert(device.RequestsSent == 6 && device.PacketsRead == 6);
    assert(device.CompleteMessages == 5);
    assert(device.Interfaces[APPLE_SPI_DEVICE_KEYBOARD].NameLength == 8);
    assert(device.Interfaces[APPLE_SPI_DEVICE_TRACKPAD].ReportDescriptorLength ==
           7);
}

static void
TestUnrelatedResponsesAreIgnored(void)
{
    FAKE_TRANSPORT fake = { 0 };
    APPLE_SPI_HID_TRANSPORT_IO io = MakeIo(&fake);
    APPLE_SPI_HID_DEVICE device;

    fake.InjectUnrelatedResponse = 1;
    QueueBootPacket(&fake);
    AppleSpiHidDeviceInitialize(&device, &io);
    assert(AppleSpiHidDiscover(&device) == AppleSpiHidSuccess);
    assert(fake.Requests == 6);
    assert(fake.QueueCount == 0);
}

static void
TestBadWriteStatus(void)
{
    FAKE_TRANSPORT fake = { 0 };
    APPLE_SPI_HID_TRANSPORT_IO io = MakeIo(&fake);
    APPLE_SPI_HID_DEVICE device;

    fake.BadWriteStatus = 1;
    QueueBootPacket(&fake);
    AppleSpiHidDeviceInitialize(&device, &io);
    assert(AppleSpiHidDiscover(&device) == AppleSpiHidSuccess);
    assert(device.WriteStatusMismatches == 6);
    assert(!fake.ChipSelectActive);
}

static void
TestInputReports(void)
{
    FAKE_TRANSPORT fake = { 0 };
    APPLE_SPI_HID_TRANSPORT_IO io = MakeIo(&fake);
    APPLE_SPI_HID_DEVICE device;
    APPLE_SPI_HID_INPUT_REPORT report;
    static const uint8_t keyboardReport[] = { 1, 2, 3, 4 };
    static const uint8_t trackpadReport[] = { 5, 6, 7, 8, 9 };

    QueueBootPacket(&fake);
    AppleSpiHidDeviceInitialize(&device, &io);
    assert(AppleSpiHidDiscover(&device) == AppleSpiHidSuccess);

    QueueInputReport(&fake, APPLE_SPI_DEVICE_KEYBOARD, keyboardReport,
                     sizeof(keyboardReport));
    assert(AppleSpiHidReadInputReport(&device, 100000, &report) ==
           AppleSpiHidSuccess);
    assert(report.Device == APPLE_SPI_DEVICE_KEYBOARD);
    assert(report.Length == sizeof(keyboardReport));
    assert(memcmp(report.Data, keyboardReport, sizeof(keyboardReport)) == 0);

    QueueInputReport(&fake, APPLE_SPI_DEVICE_TRACKPAD, trackpadReport,
                     sizeof(trackpadReport));
    assert(AppleSpiHidReadInputReport(&device, 100000, &report) ==
           AppleSpiHidSuccess);
    assert(report.Device == APPLE_SPI_DEVICE_TRACKPAD);
    assert(report.Length == sizeof(trackpadReport));
    assert(memcmp(report.Data, trackpadReport, sizeof(trackpadReport)) == 0);

    assert(AppleSpiHidReadInputReport(&device, 1000, &report) ==
           AppleSpiHidTimeout);
}

static void
TestInvalidInputReportLengths(void)
{
    FAKE_TRANSPORT fake = { 0 };
    APPLE_SPI_HID_TRANSPORT_IO io = MakeIo(&fake);
    APPLE_SPI_HID_DEVICE device;
    APPLE_SPI_HID_INPUT_REPORT report;
    uint8_t oversized[65] = { 0 };

    QueueBootPacket(&fake);
    AppleSpiHidDeviceInitialize(&device, &io);
    assert(AppleSpiHidDiscover(&device) == AppleSpiHidSuccess);

    QueueInputReport(&fake, APPLE_SPI_DEVICE_KEYBOARD, NULL, 0);
    assert(AppleSpiHidReadInputReport(&device, 100000, &report) ==
           AppleSpiHidMessageInvalid);

    QueueInputReport(&fake, APPLE_SPI_DEVICE_KEYBOARD, oversized,
                     sizeof(oversized));
    assert(AppleSpiHidReadInputReport(&device, 100000, &report) ==
           AppleSpiHidReportTooLarge);
}

static void
TestOutputReports(void)
{
    FAKE_TRANSPORT fake = { 0 };
    APPLE_SPI_HID_TRANSPORT_IO io = MakeIo(&fake);
    APPLE_SPI_HID_DEVICE device;
    static const uint8_t ledReport[] = { 1, 2 };
    static const uint8_t modeReport[] = { 2, 1 };

    QueueBootPacket(&fake);
    AppleSpiHidDeviceInitialize(&device, &io);
    assert(AppleSpiHidDiscover(&device) == AppleSpiHidSuccess);

    assert(AppleSpiHidSendOutputReport(&device,
                                       APPLE_SPI_DEVICE_KEYBOARD,
                                       ledReport, sizeof(ledReport)) ==
           AppleSpiHidSuccess);
    assert(fake.LastTarget == APPLE_SPI_DEVICE_KEYBOARD);
    assert(fake.LastType == 0x51);
    assert(fake.LastSubtype == APPLE_SPI_DEVICE_KEYBOARD);
    assert(fake.LastPayloadLength == sizeof(ledReport));
    assert(memcmp(fake.LastPayload, ledReport, sizeof(ledReport)) == 0);

    assert(AppleSpiHidSetFeature(&device, APPLE_SPI_DEVICE_TRACKPAD,
                                 APPLE_SPI_DEVICE_TRACKPAD, modeReport,
                                 sizeof(modeReport)) == AppleSpiHidSuccess);
    assert(fake.LastTarget == APPLE_SPI_DEVICE_TRACKPAD);
    assert(fake.LastType == 0x52);
    assert(fake.LastSubtype == APPLE_SPI_DEVICE_TRACKPAD);
    assert(fake.LastPayloadLength == sizeof(modeReport));
    assert(memcmp(fake.LastPayload, modeReport, sizeof(modeReport)) == 0);
    assert(fake.QueueCount == 0);
}

static void
TestGetFeature(void)
{
    FAKE_TRANSPORT fake = { 0 };
    APPLE_SPI_HID_TRANSPORT_IO io = MakeIo(&fake);
    APPLE_SPI_HID_DEVICE device;
    uint8_t report[8] = { 0 };
    uint16_t reportLength;

    QueueBootPacket(&fake);
    AppleSpiHidDeviceInitialize(&device, &io);
    assert(AppleSpiHidDiscover(&device) == AppleSpiHidSuccess);

    assert(AppleSpiHidGetFeature(&device, APPLE_SPI_DEVICE_TRACKPAD, 2,
                                 report, sizeof(report), &reportLength) ==
           AppleSpiHidSuccess);
    assert(reportLength == 3);
    assert(report[0] == 2 && report[1] == 0xaa && report[2] == 0xbb);
    assert(fake.LastTarget == APPLE_SPI_DEVICE_TRACKPAD);
    assert(fake.LastType == 0x32 && fake.LastSubtype == 2);

    assert(AppleSpiHidGetFeature(&device, APPLE_SPI_DEVICE_TRACKPAD, 2,
                                 report, 2, &reportLength) ==
           AppleSpiHidBufferTooSmall);
    assert(reportLength == 0);
}

int
main(void)
{
    TestDiscovery();
    TestBootTimeout();
    TestDeviceInfoTimeoutTelemetry();
    TestManagementInfoTimeoutIsNonFatal();
    TestUnrelatedResponsesAreIgnored();
    TestBadWriteStatus();
    TestInputReports();
    TestInvalidInputReportLengths();
    TestOutputReports();
    TestGetFeature();
    puts("AppleSpiTransport tests passed");
    return 0;
}
