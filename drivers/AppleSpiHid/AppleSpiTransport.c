/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Apple SPI-HID discovery transport derived from Asahi Linux
 * drivers/hid/spi-hid/spi-hid-apple-core.c and the j316s DTS timing.
 */

#include "AppleSpiTransport.h"

#include <string.h>

#define APPLE_SPI_CS_SETUP_US 65U
#define APPLE_SPI_CS_HOLD_US 65U
#define APPLE_SPI_CS_INACTIVE_US 250U
#define APPLE_SPI_WRITE_READ_DELAY_US 200U

static const uint8_t AppleSpiWriteStatusOk[4] = { 0xac, 0x27, 0x68, 0xd5 };

static int
AppleSpiHidIoIsValid(
    const APPLE_SPI_HID_TRANSPORT_IO *Io
    )
{
    return Io != NULL && Io->Transfer != NULL &&
           Io->SetChipSelect != NULL && Io->StallUs != NULL &&
           Io->GetTimeUs != NULL && Io->IsReady != NULL;
}

void
AppleSpiHidDeviceInitialize(
    APPLE_SPI_HID_DEVICE *Device,
    const APPLE_SPI_HID_TRANSPORT_IO *Io
    )
{
    if (Device == NULL)
        return;

    memset(Device, 0, sizeof(*Device));
    if (Io != NULL)
        Device->Io = *Io;
    AppleSpiReassemblyInitialize(&Device->Reassembly, Device->MessageBuffer,
                                 sizeof(Device->MessageBuffer));
}

static void
AppleSpiHidEndTransfer(
    APPLE_SPI_HID_DEVICE *Device
    )
{
    Device->Io.StallUs(Device->Io.Context, APPLE_SPI_CS_HOLD_US);
    Device->Io.SetChipSelect(Device->Io.Context, 0);
    Device->Io.StallUs(Device->Io.Context, APPLE_SPI_CS_INACTIVE_US);
}

APPLE_SPI_HID_STATUS
AppleSpiHidReadPacket(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t Packet[APPLE_SPI_PACKET_SIZE],
    APPLE_SPI_PACKET_VIEW *View
    )
{
    APPLE_SPI_PROTOCOL_STATUS protocolStatus;
    int transferStatus;

    if (Device == NULL || Packet == NULL || View == NULL ||
        !AppleSpiHidIoIsValid(&Device->Io))
        return AppleSpiHidInvalidArgument;

    Device->Io.SetChipSelect(Device->Io.Context, 1);
    Device->Io.StallUs(Device->Io.Context, APPLE_SPI_CS_SETUP_US);
    transferStatus = Device->Io.Transfer(Device->Io.Context, NULL, Packet,
                                         APPLE_SPI_PACKET_SIZE);
    AppleSpiHidEndTransfer(Device);
    if (transferStatus != 0)
        return AppleSpiHidTransferFailed;

    protocolStatus = AppleSpiValidatePacket(Packet, View);
    if (protocolStatus != AppleSpiProtocolSuccess)
        return AppleSpiHidPacketInvalid;

    Device->PacketsRead++;
    Device->LastPacketFlags = View->Flags;
    Device->LastPacketDevice = View->Device;
    Device->LastPacketLength = View->Length;
    return AppleSpiHidSuccess;
}

APPLE_SPI_HID_STATUS
AppleSpiHidWritePacket(
    APPLE_SPI_HID_DEVICE *Device,
    const uint8_t Packet[APPLE_SPI_PACKET_SIZE]
    )
{
    uint8_t statusPacket[sizeof(AppleSpiWriteStatusOk)] = { 0 };
    int transferStatus;

    if (Device == NULL || Packet == NULL ||
        !AppleSpiHidIoIsValid(&Device->Io))
        return AppleSpiHidInvalidArgument;

    Device->Io.SetChipSelect(Device->Io.Context, 1);
    Device->Io.StallUs(Device->Io.Context, APPLE_SPI_CS_SETUP_US);
    transferStatus = Device->Io.Transfer(Device->Io.Context, Packet, NULL,
                                         APPLE_SPI_PACKET_SIZE);
    if (transferStatus == 0) {
        Device->Io.StallUs(Device->Io.Context,
                           APPLE_SPI_WRITE_READ_DELAY_US);
        transferStatus = Device->Io.Transfer(Device->Io.Context, NULL,
                                             statusPacket,
                                             sizeof(statusPacket));
    }
    AppleSpiHidEndTransfer(Device);

    if (transferStatus != 0)
        return AppleSpiHidTransferFailed;
    if (memcmp(statusPacket, AppleSpiWriteStatusOk,
               sizeof(AppleSpiWriteStatusOk)) != 0)
        return AppleSpiHidWriteStatusInvalid;
    return AppleSpiHidSuccess;
}

static APPLE_SPI_HID_STATUS
AppleSpiHidWaitReady(
    APPLE_SPI_HID_DEVICE *Device,
    uint64_t TimeoutUs
    )
{
    uint64_t start = Device->Io.GetTimeUs(Device->Io.Context);

    while (!Device->Io.IsReady(Device->Io.Context)) {
        if (Device->Io.GetTimeUs(Device->Io.Context) - start >= TimeoutUs)
            return AppleSpiHidTimeout;
        Device->Io.StallUs(Device->Io.Context, 100);
    }
    return AppleSpiHidSuccess;
}

static APPLE_SPI_HID_STATUS
AppleSpiHidWaitForMessage(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t ExpectedPacketDevice,
    uint8_t ExpectedType,
    uint8_t ExpectedSubtype,
    uint8_t ExpectedDevice,
    int MatchMessageDevice,
    APPLE_SPI_MESSAGE_VIEW *Message
    )
{
    uint64_t start = Device->Io.GetTimeUs(Device->Io.Context);

    for (;;) {
        uint8_t packet[APPLE_SPI_PACKET_SIZE];
        APPLE_SPI_PACKET_VIEW packetView;
        APPLE_SPI_PROTOCOL_STATUS protocolStatus;
        APPLE_SPI_HID_STATUS status;
        int complete;

        status = AppleSpiHidWaitReady(Device,
                                      APPLE_SPI_HID_RESPONSE_TIMEOUT_US);
        if (status != AppleSpiHidSuccess)
            return status;
        status = AppleSpiHidReadPacket(Device, packet, &packetView);
        if (status != AppleSpiHidSuccess)
            return status;

        if (AppleSpiPacketIsBootIndication(&packetView))
            continue;
        protocolStatus = AppleSpiReassemblyAdd(&Device->Reassembly,
                                               &packetView, &complete);
        if (protocolStatus != AppleSpiProtocolSuccess)
            return AppleSpiHidMessageInvalid;
        if (!complete)
            continue;

        protocolStatus = AppleSpiValidateMessage(Device->MessageBuffer,
                                                 Device->Reassembly.Received,
                                                 Message);
        if (protocolStatus != AppleSpiProtocolSuccess)
            return AppleSpiHidMessageInvalid;
        Device->CompleteMessages++;
        Device->LastMessageFlags = packetView.Flags;
        Device->LastMessagePacketDevice = Device->Reassembly.Device;
        Device->LastMessageType = Message->Type;
        Device->LastMessageSubtype = Message->Subtype;
        Device->LastMessageDevice = Message->Device;
        Device->LastMessageId = Message->Id;
        Device->LastMessagePayloadLength = Message->PayloadLength;
        if (packetView.Flags == APPLE_SPI_PACKET_WRITE &&
            Device->Reassembly.Device == ExpectedPacketDevice &&
            Message->Type == ExpectedType &&
            Message->Subtype == ExpectedSubtype &&
            (!MatchMessageDevice || Message->Device == ExpectedDevice))
            return AppleSpiHidSuccess;

        if (Device->Io.GetTimeUs(Device->Io.Context) - start >=
            APPLE_SPI_HID_RESPONSE_TIMEOUT_US)
            return AppleSpiHidUnexpectedResponse;
    }
}

static APPLE_SPI_HID_STATUS
AppleSpiHidRequest(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t Subtype,
    uint8_t Interface,
    uint16_t ResponseLength,
    APPLE_SPI_MESSAGE_VIEW *Response
    )
{
    uint8_t packet[APPLE_SPI_PACKET_SIZE];
    uint8_t messageId;
    APPLE_SPI_PROTOCOL_STATUS protocolStatus;
    APPLE_SPI_HID_STATUS status;

    messageId = Device->MessageId++;
    protocolStatus = AppleSpiBuildRequest(APPLE_SPI_DEVICE_INFO, 0x20,
                                          Subtype, Interface,
                                          messageId, ResponseLength,
                                          NULL, 0, packet);
    if (protocolStatus != AppleSpiProtocolSuccess)
        return AppleSpiHidMessageInvalid;
    status = AppleSpiHidWritePacket(Device, packet);
    if (status == AppleSpiHidWriteStatusInvalid)
        Device->WriteStatusMismatches++;
    else if (status != AppleSpiHidSuccess)
        return status;
    Device->RequestsSent++;
    return AppleSpiHidWaitForMessage(Device, APPLE_SPI_DEVICE_INFO, 0x20,
                                     Subtype, Interface, 1, Response);
}

static void
AppleSpiHidCopySlice(
    uint8_t *Destination,
    size_t Capacity,
    uint16_t *DestinationLength,
    const APPLE_SPI_BYTE_SLICE *Source
    )
{
    size_t length = Source->Length < Capacity ? Source->Length : Capacity;

    if (length != 0)
        memcpy(Destination, Source->Data, length);
    *DestinationLength = (uint16_t)length;
}

APPLE_SPI_HID_STATUS
AppleSpiHidDiscover(
    APPLE_SPI_HID_DEVICE *Device
    )
{
    uint8_t packet[APPLE_SPI_PACKET_SIZE];
    APPLE_SPI_PACKET_VIEW packetView;
    APPLE_SPI_MESSAGE_VIEW response;
    APPLE_SPI_DEVICE_INFO_VIEW deviceInfo;
    APPLE_SPI_PROTOCOL_STATUS protocolStatus;
    APPLE_SPI_HID_STATUS status;
    unsigned int index;

    if (Device == NULL || !AppleSpiHidIoIsValid(&Device->Io))
        return AppleSpiHidInvalidArgument;

    Device->DiscoveryStage = AppleSpiHidDiscoveryBootReady;
    Device->DiscoveryIndex = 0;
    status = AppleSpiHidWaitReady(Device, APPLE_SPI_HID_RESPONSE_TIMEOUT_US);
    if (status != AppleSpiHidSuccess)
        return status;
    Device->DiscoveryStage = AppleSpiHidDiscoveryBootRead;
    status = AppleSpiHidReadPacket(Device, packet, &packetView);
    if (status != AppleSpiHidSuccess)
        return status;
    if (!AppleSpiPacketIsBootIndication(&packetView))
        return AppleSpiHidUnexpectedResponse;

    Device->DiscoveryStage = AppleSpiHidDiscoveryDeviceInfoRequest;
    status = AppleSpiHidRequest(Device, 0x01, APPLE_SPI_DEVICE_INFO, 0,
                                &response);
    if (status != AppleSpiHidSuccess)
        return status;
    Device->DiscoveryStage = AppleSpiHidDiscoveryDeviceInfoParse;
    protocolStatus = AppleSpiParseDeviceInfo(response.Payload,
                                             response.PayloadLength,
                                             &deviceInfo);
    if (protocolStatus != AppleSpiProtocolSuccess)
        return AppleSpiHidMessageInvalid;
    if (deviceInfo.NumberOfDevices < 3)
        return AppleSpiHidDeviceUnsupported;

    Device->NumberOfDevices = deviceInfo.NumberOfDevices;
    Device->VendorId = deviceInfo.VendorId;
    Device->ProductId = deviceInfo.ProductId;
    Device->VersionNumber = deviceInfo.VersionNumber;
    AppleSpiHidCopySlice(Device->Vendor, sizeof(Device->Vendor),
                         &Device->VendorLength, &deviceInfo.Vendor);
    AppleSpiHidCopySlice(Device->Product, sizeof(Device->Product),
                         &Device->ProductLength, &deviceInfo.Product);
    AppleSpiHidCopySlice(Device->Serial, sizeof(Device->Serial),
                         &Device->SerialLength, &deviceInfo.Serial);

    for (index = 0; index < 3; index++) {
        APPLE_SPI_INTERFACE_INFO_VIEW interfaceInfo;
        APPLE_SPI_HID_INTERFACE *interface = &Device->Interfaces[index];

        Device->DiscoveryStage = AppleSpiHidDiscoveryInterfaceInfoRequest;
        Device->DiscoveryIndex = (uint8_t)index;
        status = AppleSpiHidRequest(Device, 0x02, (uint8_t)index,
                                    APPLE_SPI_HID_DESCRIPTOR_MAX, &response);
        if (index == APPLE_SPI_DEVICE_MANAGEMENT) {
            Device->ManagementInterfaceStatus = status;
            if (status == AppleSpiHidTimeout)
                continue;
        }
        if (status != AppleSpiHidSuccess)
            return status;
        Device->DiscoveryStage = AppleSpiHidDiscoveryInterfaceInfoParse;
        protocolStatus = AppleSpiParseInterfaceInfo(response.Payload,
                                                    response.PayloadLength,
                                                    &interfaceInfo);
        if (protocolStatus != AppleSpiProtocolSuccess)
            return AppleSpiHidMessageInvalid;
        interface->InterfaceNumber = interfaceInfo.InterfaceNumber;
        interface->CountryCode = interfaceInfo.CountryCode;
        interface->MaximumInputReportLength =
            interfaceInfo.MaximumInputReportLength;
        interface->MaximumOutputReportLength =
            interfaceInfo.MaximumOutputReportLength;
        interface->MaximumControlReportLength =
            interfaceInfo.MaximumControlReportLength;
        AppleSpiHidCopySlice(interface->Name, sizeof(interface->Name),
                             &interface->NameLength, &interfaceInfo.Name);
    }

    for (index = APPLE_SPI_DEVICE_KEYBOARD;
         index <= APPLE_SPI_DEVICE_TRACKPAD; index++) {
        APPLE_SPI_HID_INTERFACE *interface = &Device->Interfaces[index];

        Device->DiscoveryStage = AppleSpiHidDiscoveryDescriptorRequest;
        Device->DiscoveryIndex = (uint8_t)index;
        status = AppleSpiHidRequest(Device, 0x10, (uint8_t)index,
                                    APPLE_SPI_HID_DESCRIPTOR_MAX, &response);
        if (status != AppleSpiHidSuccess)
            return status;
        Device->DiscoveryStage = AppleSpiHidDiscoveryDescriptorCopy;
        if (response.PayloadLength == 0 ||
            response.PayloadLength > sizeof(interface->ReportDescriptor))
            return AppleSpiHidDescriptorTooLarge;
        memcpy(interface->ReportDescriptor, response.Payload,
               response.PayloadLength);
        interface->ReportDescriptorLength = response.PayloadLength;
    }

    Device->DiscoveryStage = AppleSpiHidDiscoveryComplete;
    return AppleSpiHidSuccess;
}

APPLE_SPI_HID_STATUS
AppleSpiHidReadInputReport(
    APPLE_SPI_HID_DEVICE *Device,
    uint64_t TimeoutUs,
    APPLE_SPI_HID_INPUT_REPORT *Report
    )
{
    uint64_t start;

    if (Device == NULL || Report == NULL ||
        !AppleSpiHidIoIsValid(&Device->Io))
        return AppleSpiHidInvalidArgument;

    memset(Report, 0, sizeof(*Report));
    start = Device->Io.GetTimeUs(Device->Io.Context);
    for (;;) {
        uint8_t packet[APPLE_SPI_PACKET_SIZE];
        APPLE_SPI_PACKET_VIEW packetView;
        APPLE_SPI_MESSAGE_VIEW messageView;
        APPLE_SPI_PROTOCOL_STATUS protocolStatus;
        APPLE_SPI_HID_STATUS status;
        uint64_t elapsed = Device->Io.GetTimeUs(Device->Io.Context) - start;
        int complete;

        if (elapsed >= TimeoutUs)
            return AppleSpiHidTimeout;
        status = AppleSpiHidWaitReady(Device, TimeoutUs - elapsed);
        if (status != AppleSpiHidSuccess)
            return status;
        status = AppleSpiHidReadPacket(Device, packet, &packetView);
        if (status != AppleSpiHidSuccess)
            return status;
        if (AppleSpiPacketIsBootIndication(&packetView))
            continue;

        protocolStatus = AppleSpiReassemblyAdd(&Device->Reassembly,
                                               &packetView, &complete);
        if (protocolStatus != AppleSpiProtocolSuccess)
            return AppleSpiHidMessageInvalid;
        if (!complete)
            continue;
        protocolStatus = AppleSpiValidateMessage(Device->MessageBuffer,
                                                 Device->Reassembly.Received,
                                                 &messageView);
        if (protocolStatus != AppleSpiProtocolSuccess)
            return AppleSpiHidMessageInvalid;

        if (Device->Reassembly.Flags != APPLE_SPI_PACKET_READ ||
            messageView.Type != 0x10)
            continue;
        if (Device->Reassembly.Device != APPLE_SPI_DEVICE_KEYBOARD &&
            Device->Reassembly.Device != APPLE_SPI_DEVICE_TRACKPAD)
            continue;
        if (messageView.PayloadLength == 0)
            return AppleSpiHidMessageInvalid;
        if (Device->Interfaces[Device->Reassembly.Device]
                    .MaximumInputReportLength != 0 &&
            messageView.PayloadLength >
                Device->Interfaces[Device->Reassembly.Device]
                    .MaximumInputReportLength)
            return AppleSpiHidReportTooLarge;

        Report->Device = Device->Reassembly.Device;
        Report->Data = messageView.Payload;
        Report->Length = messageView.PayloadLength;
        return AppleSpiHidSuccess;
    }
}

static APPLE_SPI_HID_STATUS
AppleSpiHidSendReport(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t Interface,
    uint8_t MessageType,
    uint8_t MessageSubtype,
    uint16_t ResponseLength,
    const uint8_t *Report,
    uint16_t ReportLength
    )
{
    uint8_t packet[APPLE_SPI_PACKET_SIZE];
    APPLE_SPI_PROTOCOL_STATUS protocolStatus;
    APPLE_SPI_HID_STATUS status;

    if (Device == NULL ||
        (Interface != APPLE_SPI_DEVICE_KEYBOARD &&
         Interface != APPLE_SPI_DEVICE_TRACKPAD) ||
        (Report == NULL && ReportLength != 0) ||
        !AppleSpiHidIoIsValid(&Device->Io))
        return AppleSpiHidInvalidArgument;

    protocolStatus = AppleSpiBuildRequest(Interface, MessageType,
                                          MessageSubtype, 0,
                                          Device->MessageId++, ResponseLength,
                                          Report, ReportLength, packet);
    if (protocolStatus != AppleSpiProtocolSuccess)
        return AppleSpiHidMessageInvalid;
    status = AppleSpiHidWritePacket(Device, packet);
    if (status == AppleSpiHidWriteStatusInvalid) {
        Device->WriteStatusMismatches++;
        return AppleSpiHidSuccess;
    }
    return status;
}

APPLE_SPI_HID_STATUS
AppleSpiHidSendOutputReport(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t Interface,
    const uint8_t *Report,
    uint16_t ReportLength
    )
{
    return AppleSpiHidSendReport(Device, Interface, 0x51, Interface, 0,
                                 Report, ReportLength);
}

APPLE_SPI_HID_STATUS
AppleSpiHidSetFeature(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t Interface,
    uint8_t ReportId,
    const uint8_t *Report,
    uint16_t ReportLength
    )
{
    return AppleSpiHidSendReport(Device, Interface, 0x52, ReportId, 2,
                                 Report, ReportLength);
}

APPLE_SPI_HID_STATUS
AppleSpiHidGetFeature(
    APPLE_SPI_HID_DEVICE *Device,
    uint8_t Interface,
    uint8_t ReportId,
    uint8_t *Report,
    uint16_t ReportCapacity,
    uint16_t *ReportLength
    )
{
    uint8_t packet[APPLE_SPI_PACKET_SIZE];
    uint8_t messageId;
    APPLE_SPI_MESSAGE_VIEW response;
    APPLE_SPI_PROTOCOL_STATUS protocolStatus;
    APPLE_SPI_HID_STATUS status;

    if (Device == NULL || Report == NULL || ReportLength == NULL ||
        ReportCapacity == 0 ||
        (Interface != APPLE_SPI_DEVICE_KEYBOARD &&
         Interface != APPLE_SPI_DEVICE_TRACKPAD) ||
        !AppleSpiHidIoIsValid(&Device->Io))
        return AppleSpiHidInvalidArgument;

    *ReportLength = 0;
    messageId = Device->MessageId++;
    protocolStatus = AppleSpiBuildRequest(Interface, 0x32, ReportId, 0,
                                          messageId, ReportCapacity,
                                          NULL, 0, packet);
    if (protocolStatus != AppleSpiProtocolSuccess)
        return AppleSpiHidMessageInvalid;
    status = AppleSpiHidWritePacket(Device, packet);
    if (status == AppleSpiHidWriteStatusInvalid)
        Device->WriteStatusMismatches++;
    else if (status != AppleSpiHidSuccess)
        return status;

    status = AppleSpiHidWaitForMessage(Device, Interface, 0x32, ReportId, 0,
                                       0, &response);
    if (status != AppleSpiHidSuccess)
        return status;
    if (response.PayloadLength > ReportCapacity)
        return AppleSpiHidBufferTooSmall;
    memcpy(Report, response.Payload, response.PayloadLength);
    *ReportLength = response.PayloadLength;
    return AppleSpiHidSuccess;
}
