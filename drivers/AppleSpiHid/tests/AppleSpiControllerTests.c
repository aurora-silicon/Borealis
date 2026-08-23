/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#include "../AppleSpiController.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define CTRL 0x000U
#define PIN 0x00cU
#define TXDATA 0x010U
#define RXDATA 0x020U
#define CLKDIV 0x030U
#define RXCNT 0x034U
#define TXCNT 0x04cU
#define FIFOSTAT 0x10cU
#define IE_XFER 0x130U
#define IF_XFER 0x134U
#define IE_FIFO 0x138U
#define IF_FIFO 0x13cU
#define SHIFTCFG 0x150U

typedef struct _FAKE_SPI {
    uint32_t Registers[0x16c / sizeof(uint32_t)];
    uint8_t Transmit[512];
    uint8_t Receive[512];
    size_t TransmitCount;
    size_t ReceiveCount;
    size_t ReceiveRead;
    uint64_t TimeUs;
    int Running;
    int SuppressEvents;
    unsigned int CompletionResets;
    unsigned int CompletionWaits;
} FAKE_SPI;

static uint32_t
FakeRead32(
    void *Context,
    uint32_t Offset
    )
{
    FAKE_SPI *fake = Context;

    if (Offset == FIFOSTAT) {
        size_t available = fake->ReceiveCount - fake->ReceiveRead;
        if (available > 16)
            available = 16;
        return (uint32_t)available << 24;
    }
    if (Offset == RXDATA)
        return fake->Receive[fake->ReceiveRead++];
    if (Offset == IF_FIFO && fake->Running && !fake->SuppressEvents) {
        uint32_t flags = 0;
        if (fake->TransmitCount < fake->Registers[TXCNT / 4])
            flags |= 1U << 5;
        if (fake->ReceiveRead < fake->Registers[RXCNT / 4])
            flags |= 1U << 4;
        return flags;
    }
    if (Offset == IF_XFER && fake->Running && !fake->SuppressEvents) {
        uint32_t flags = 0;
        if (fake->TransmitCount == fake->Registers[TXCNT / 4] &&
            fake->Registers[TXCNT / 4] != 0)
            flags |= 1U << 1;
        if (fake->ReceiveRead == fake->Registers[RXCNT / 4] &&
            fake->Registers[RXCNT / 4] != 0)
            flags |= 1U;
        return flags;
    }
    return fake->Registers[Offset / 4];
}

static void
FakeWrite32(
    void *Context,
    uint32_t Offset,
    uint32_t Value
    )
{
    FAKE_SPI *fake = Context;

    if (Offset == TXDATA) {
        fake->Transmit[fake->TransmitCount++] = (uint8_t)Value;
        return;
    }
    if (Offset == CTRL)
        fake->Running = Value == 1;
    if (Offset == IF_XFER || Offset == IF_FIFO)
        return;
    fake->Registers[Offset / 4] = Value;
}

static uint64_t
FakeGetTimeUs(
    void *Context
    )
{
    FAKE_SPI *fake = Context;

    return fake->TimeUs;
}

static void
FakeStallUs(
    void *Context,
    uint32_t Microseconds
    )
{
    FAKE_SPI *fake = Context;

    fake->TimeUs += Microseconds;
}

static void
FakeResetCompletion(
    void *Context
    )
{
    FAKE_SPI *fake = Context;

    fake->CompletionResets++;
}

static int
FakeWaitForCompletion(
    void *Context,
    uint64_t TimeoutUs
    )
{
    FAKE_SPI *fake = Context;
    uint32_t fifo;
    uint32_t transfer;

    fake->CompletionWaits++;
    if (fake->SuppressEvents) {
        fake->TimeUs += TimeoutUs;
        return -1;
    }

    fifo = FakeRead32(fake, IF_FIFO) & fake->Registers[IE_FIFO / 4];
    transfer = FakeRead32(fake, IF_XFER) &
        fake->Registers[IE_XFER / 4];
    if (fifo == 0 && transfer == 0)
        return -1;

    fake->Registers[IE_FIFO / 4] = 0;
    fake->Registers[IE_XFER / 4] = 0;
    return 0;
}

static APPLE_SPI_CONTROLLER_IO
MakeIoWithInterrupts(
    FAKE_SPI *Fake,
    int UseInterrupts
    )
{
    APPLE_SPI_CONTROLLER_IO io = {
        Fake, FakeRead32, FakeWrite32, FakeGetTimeUs, FakeStallUs,
        UseInterrupts ? FakeResetCompletion : NULL,
        UseInterrupts ? FakeWaitForCompletion : NULL
    };

    return io;
}

static APPLE_SPI_CONTROLLER_IO
MakeIo(
    FAKE_SPI *Fake
    )
{
    return MakeIoWithInterrupts(Fake, 0);
}

static void
TestInitialization(void)
{
    FAKE_SPI fake = { 0 };
    APPLE_SPI_CONTROLLER_IO io = MakeIo(&fake);

    assert(AppleSpiControllerInitialize(&io, 1068000000U, 8000000U) ==
           AppleSpiControllerSuccess);
    assert(fake.Registers[CLKDIV / 4] == 134);
    assert(((fake.Registers[SHIFTCFG / 4] >> 16) & 0x3fU) == 8);
    assert((fake.Registers[PIN / 4] & (1U << 1)) != 0);

    AppleSpiControllerSetChipSelect(&io, 1);
    assert((fake.Registers[PIN / 4] & (1U << 1)) == 0);
    AppleSpiControllerSetChipSelect(&io, 0);
    assert((fake.Registers[PIN / 4] & (1U << 1)) != 0);
}

static void
TestTransmit(void)
{
    FAKE_SPI fake = { 0 };
    APPLE_SPI_CONTROLLER_IO io = MakeIo(&fake);
    uint8_t data[256];
    size_t index;

    for (index = 0; index < sizeof(data); index++)
        data[index] = (uint8_t)index;
    assert(AppleSpiControllerTransfer(&io, data, NULL, sizeof(data)) ==
           AppleSpiControllerSuccess);
    assert(fake.TransmitCount == sizeof(data));
    assert(memcmp(fake.Transmit, data, sizeof(data)) == 0);
    assert(!fake.Running);
}

static void
TestReceive(void)
{
    FAKE_SPI fake = { 0 };
    APPLE_SPI_CONTROLLER_IO io = MakeIo(&fake);
    uint8_t output[256] = { 0 };
    size_t index;

    fake.ReceiveCount = sizeof(output);
    for (index = 0; index < fake.ReceiveCount; index++)
        fake.Receive[index] = (uint8_t)(255 - index);
    assert(AppleSpiControllerTransfer(&io, NULL, output, sizeof(output)) ==
           AppleSpiControllerSuccess);
    assert(memcmp(fake.Receive, output, sizeof(output)) == 0);
    assert(!fake.Running);
}

static void
TestInterruptDrivenReceive(void)
{
    FAKE_SPI fake = { 0 };
    APPLE_SPI_CONTROLLER_IO io = MakeIoWithInterrupts(&fake, 1);
    uint8_t output[256] = { 0 };
    size_t index;

    fake.ReceiveCount = sizeof(output);
    for (index = 0; index < fake.ReceiveCount; index++)
        fake.Receive[index] = (uint8_t)(255 - index);
    assert(AppleSpiControllerTransfer(&io, NULL, output, sizeof(output)) ==
           AppleSpiControllerSuccess);
    assert(memcmp(fake.Receive, output, sizeof(output)) == 0);
    assert(fake.CompletionResets != 0);
    assert(fake.CompletionWaits == fake.CompletionResets);
    assert(fake.TimeUs == 0);
    assert(fake.Registers[IE_FIFO / 4] == 0);
    assert(fake.Registers[IE_XFER / 4] == 0);
}

static void
TestInterruptService(void)
{
    FAKE_SPI fake = { 0 };
    APPLE_SPI_CONTROLLER_IO io = MakeIo(&fake);

    fake.Running = 1;
    fake.ReceiveCount = 1;
    fake.Registers[RXCNT / 4] = 1;
    fake.Registers[IE_FIFO / 4] = 1U << 4;
    assert(AppleSpiControllerServiceInterrupt(&io));
    assert(fake.Registers[IE_FIFO / 4] == 0);
    assert(fake.Registers[IE_XFER / 4] == 0);
    assert(!AppleSpiControllerServiceInterrupt(&io));
}

static void
TestTimeout(void)
{
    FAKE_SPI fake = { 0 };
    APPLE_SPI_CONTROLLER_IO io = MakeIo(&fake);
    uint8_t output[4];

    fake.SuppressEvents = 1;
    assert(AppleSpiControllerTransfer(&io, NULL, output, sizeof(output)) ==
           AppleSpiControllerTimeout);
    assert(fake.TimeUs == APPLE_SPI_TRANSFER_TIMEOUT_US);
    assert(!fake.Running);
}

static void
TestInterruptTimeout(void)
{
    FAKE_SPI fake = { 0 };
    APPLE_SPI_CONTROLLER_IO io = MakeIoWithInterrupts(&fake, 1);
    uint8_t output[4];

    fake.SuppressEvents = 1;
    assert(AppleSpiControllerTransfer(&io, NULL, output, sizeof(output)) ==
           AppleSpiControllerTimeout);
    assert(fake.TimeUs == APPLE_SPI_TRANSFER_TIMEOUT_US);
    assert(fake.CompletionWaits == 1);
    assert(fake.Registers[IE_FIFO / 4] == 0);
    assert(fake.Registers[IE_XFER / 4] == 0);
    assert(!fake.Running);
}

int
main(void)
{
    TestInitialization();
    TestTransmit();
    TestReceive();
    TestInterruptDrivenReceive();
    TestInterruptService();
    TestTimeout();
    TestInterruptTimeout();
    puts("AppleSpiController tests passed");
    return 0;
}
