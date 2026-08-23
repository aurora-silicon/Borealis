/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../drivers/AppleBcmCommon/AppleBcmRing.h"
#include "../drivers/AppleBcmBluetooth/AppleBcmBluetoothCore.h"
#include "../drivers/AppleBcmWifi/AppleBcmWifiCore.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void
WriteLe16(uint8_t *Bytes, uint16_t Value)
{
    Bytes[0] = (uint8_t)Value;
    Bytes[1] = (uint8_t)(Value >> 8);
}

static void
WriteLe32(uint8_t *Bytes, uint32_t Value)
{
    Bytes[0] = (uint8_t)Value;
    Bytes[1] = (uint8_t)(Value >> 8);
    Bytes[2] = (uint8_t)(Value >> 16);
    Bytes[3] = (uint8_t)(Value >> 24);
}

static void
TestRingWrapAndFull(void)
{
    uint32_t storage[4] = {0};
    APPLE_BCM_RING ring;

    assert(AppleBcmRingInitialize(&ring, storage, 4, sizeof(storage[0])));
    assert(AppleBcmRingWritable(&ring) == 3);
    *(uint32_t *)AppleBcmRingReserveWrite(&ring) = 10;
    *(uint32_t *)AppleBcmRingReserveWrite(&ring) = 20;
    *(uint32_t *)AppleBcmRingReserveWrite(&ring) = 30;
    assert(AppleBcmRingReserveWrite(&ring) == NULL);
    assert(*(const uint32_t *)AppleBcmRingPeekRead(&ring) == 10);
    assert(AppleBcmRingConsume(&ring));
    *(uint32_t *)AppleBcmRingReserveWrite(&ring) = 40;
    assert(*(const uint32_t *)AppleBcmRingPeekRead(&ring) == 20);
    assert(AppleBcmRingConsume(&ring));
    assert(*(const uint32_t *)AppleBcmRingPeekRead(&ring) == 30);
    assert(AppleBcmRingConsume(&ring));
    assert(*(const uint32_t *)AppleBcmRingPeekRead(&ring) == 40);
    assert(AppleBcmRingConsume(&ring));
    assert(AppleBcmRingPeekRead(&ring) == NULL);
}

static void
TestWifiSharedAndIoctl(void)
{
    uint8_t tcm[0x400] = {0};
    uint8_t *shared = tcm + 0x100;
    APPLE_BCM_WIFI_SHARED_INFO info;
    APPLE_BCM_WIFI_IOCTL_REQUEST request;
    APPLE_BCM_WIFI_IOCTL_COMPLETION completion;
    uint16_t status;
    uint16_t length;
    uint32_t responseBufferId = 0;

    WriteLe32(shared + 0, 7 | APPLE_BCM_WIFI_SHARED_DMA_INDEX |
                          APPLE_BCM_WIFI_SHARED_DMA_2B_INDEX |
                          APPLE_BCM_WIFI_SHARED_HOST_READY_DB1);
    WriteLe16(shared + 34, 128);
    WriteLe32(shared + 36, 64);
    WriteLe32(shared + 40, 0x1800);
    WriteLe32(shared + 44, 0x1804);
    WriteLe32(shared + 48, 0x1a00);
    WriteLe32(shared + 80, 0x1234);
    WriteLe32(shared + 108, 0x5678);
    assert(AppleBcmWifiParseSharedInfo(tcm, sizeof(tcm), 0x100000,
                                      0x100100, &info));
    assert(info.Version == 7 && info.DmaIndexSize == 2);
    assert(info.MaxReceiveBufferPosts == 128);
    assert(info.RingInfoAddress == 0x1a00);
    assert(info.MailboxViaControlRing == 1);
    assert(!AppleBcmWifiParseSharedInfo(tcm, sizeof(tcm), 0x100000,
                                       0x0fffff, &info));

    AppleBcmWifiBuildIoctlRequest(&request, 0xfffe, 19, 262,
                                  UINT64_C(0x1234567887654321), 12, 256);
    assert(request.Header.Type == APPLE_BCM_WIFI_MSG_IOCTL_PTR_REQUEST);
    assert(request.BufferAddress.Low == 0x87654321);
    assert(request.BufferAddress.High == 0x12345678);

    memset(&completion, 0, sizeof(completion));
    completion.Header.Type = APPLE_BCM_WIFI_MSG_IOCTL_COMPLETE;
    completion.Header.RequestId = 0xfffe;
    completion.TransactionId = 19;
    completion.Completion.Status = 3;
    completion.ResponseLength = 42;
    /*
     * UPDATED 2026-08-01 for the corrected signature, and the change encodes
     * a real bug fix rather than a rename.
     *
     * This used to pass the completion's RequestId (0xfffe) as an EXPECTED
     * value and require it to match. It is not a request identifier: msgbuf.c
     * assigns it to ioctl_resp_pktid and looks it up in rx_pktids, so it
     * names the host RESPONSE BUFFER, not the request. Requiring it to equal
     * the request's id meant no completion could ever match, every IOCTL
     * ended in STATUS_IO_TIMEOUT, and that timeout was indistinguishable from
     * an undelivered interrupt.
     *
     * So the transaction id alone identifies the request, and the buffer
     * pktid comes back OUT through the new last parameter, so the caller can
     * repost the right buffer (brcmf_msgbuf_rxbuf_ioctlresp_post,
     * msgbuf.c:871-872).
     */
    assert(AppleBcmWifiParseIoctlCompletion(&completion, 19, &status, &length,
                                            &responseBufferId));
    assert(status == 3 && length == 42);
    assert(responseBufferId == 0xfffe);
    /* A completion for a different transaction must still be rejected -- that
     * half of the contract is unchanged -- and every out-parameter is
     * optional. */
    assert(!AppleBcmWifiParseIoctlCompletion(&completion, 20, NULL, NULL,
                                             NULL));
}

static void
TestSyntheticBarClassification(void)
{
    uint32_t wifiReversed[2] = {
        APPLE_BCM_WIFI_SYNTHETIC_BAR2_SIZE,
        APPLE_BCM_WIFI_SYNTHETIC_BAR0_SIZE,
    };
    uint32_t bluetoothOrdered[2] = {
        APPLE_BCM_BT_SYNTHETIC_BAR0_SIZE,
        APPLE_BCM_BT_SYNTHETIC_BAR2_SIZE,
    };
    uint32_t duplicate[2] = {
        APPLE_BCM_WIFI_SYNTHETIC_BAR0_SIZE,
        APPLE_BCM_WIFI_SYNTHETIC_BAR0_SIZE,
    };
    uint32_t unexpected[2] = {
        APPLE_BCM_BT_SYNTHETIC_BAR0_SIZE,
        0x400000,
    };
    uint32_t extra[3] = {
        APPLE_BCM_WIFI_SYNTHETIC_BAR0_SIZE,
        APPLE_BCM_WIFI_SYNTHETIC_BAR2_SIZE,
        0x1000,
    };
    size_t bar0;
    size_t bar2;

    assert(AppleBcmWifiClassifySyntheticBars(wifiReversed, 2, &bar0, &bar2));
    assert(bar0 == 1 && bar2 == 0);
    assert(AppleBcmBtClassifySyntheticBars(bluetoothOrdered, 2, &bar0, &bar2));
    assert(bar0 == 0 && bar2 == 1);
    assert(!AppleBcmWifiClassifySyntheticBars(duplicate, 2, &bar0, &bar2));
    assert(!AppleBcmBtClassifySyntheticBars(unexpected, 2, &bar0, &bar2));
    assert(!AppleBcmWifiClassifySyntheticBars(extra, 3, &bar0, &bar2));
    assert(!AppleBcmBtClassifySyntheticBars(NULL, 2, &bar0, &bar2));
}

static void
TestBluetoothHciRoundTrip(void)
{
    APPLE_BCM_BT_CONTEXT context;
    APPLE_BCM_BT_CONTEXT_ADDRESSES addresses = {
        .PeripheralInfo = 0x1000,
        .CompletionHeads = 0x2000,
        .TransferTails = 0x2100,
        .CompletionTails = 0x2200,
        .TransferHeads = 0x2300,
        .ControlCompletionRing = 0x3000,
        .ControlTransferRing = 0x4000,
        .Scratch = 0x5000,
    };
    APPLE_BCM_BT_TRANSFER_ENTRY transfer;
    APPLE_BCM_BT_COMPLETION_ENTRY completion = {0};
    APPLE_BCM_BT_CREATE_COMPLETION createCompletion;
    APPLE_BCM_BT_CREATE_TRANSFER createTransfer;
    uint16_t rawMessageId = AppleBcmBtEncodeMessageId(4, 7);
    uint8_t messageId = 0;

    AppleBcmBtBuildContext(&context, &addresses, 128, 32, 0x1000);
    assert(context.Version == 1 && context.Size == 0x68);
    assert(context.TransferRingCount == 9 && context.CompletionRingCount == 6);
    assert(context.ControlTransferEntryCount == 128);
    assert(context.ControlCompletionEntryCount == 32);
    assert(context.ControlCompletionDoorbell == UINT16_MAX);
    assert(AppleBcmBtEncodeDoorbell(3, 0x55aa) == 0x55aa0320);

    AppleBcmBtBuildTransfer(&transfer, rawMessageId, 0x98765000, 3, 1);
    assert(transfer.Flags == APPLE_BCM_BT_XFER_PAYLOAD_MAPPED);
    assert(transfer.Length == 3 && transfer.Payload == 0x98765000);
    completion.RingId = AppleBcmBtHciH2D;
    completion.MessageId = rawMessageId;
    completion.Length = transfer.Length;
    assert(AppleBcmBtValidateCompletion(&completion, AppleBcmBtHciH2D,
                                        4, 128, &messageId));
    assert(messageId == 7);
    assert(!AppleBcmBtValidateCompletion(&completion, AppleBcmBtAclH2D,
                                         4, 128, NULL));

    AppleBcmBtBuildCreateCompletion(&createCompletion, 2, 0x6000, 256,
                                    260);
    assert(createCompletion.MessageType == 2 &&
           createCompletion.RingId == 2 &&
           createCompletion.FooterWords == 65);
    AppleBcmBtBuildCreateTransfer(&createTransfer, 2, 0, 128, 2, 2, 0, 1);
    assert(createTransfer.MessageType == 1 &&
           createTransfer.Flags == APPLE_BCM_BT_TRANSFER_VIRTUAL);
}

int
main(void)
{
    TestRingWrapAndFull();
    TestWifiSharedAndIoctl();
    TestSyntheticBarClassification();
    TestBluetoothHciRoundTrip();
    puts("Apple BCM wireless core tests: PASS");
    return 0;
}
