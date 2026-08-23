/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Apple SPI controller core derived from Asahi Linux
 * drivers/spi/spi-apple.c. Hardware access and timing are callbacks so the
 * transfer state machine can be tested off-target before KMDF integration.
 */

#include "AppleSpiController.h"

#include <limits.h>

#define APPLE_SPI_CTRL 0x000U
#define APPLE_SPI_CTRL_RUN (1U << 0)
#define APPLE_SPI_CTRL_TX_RESET (1U << 2)
#define APPLE_SPI_CTRL_RX_RESET (1U << 3)

#define APPLE_SPI_CFG 0x004U
#define APPLE_SPI_CFG_MODE_MASK (3U << 5)
#define APPLE_SPI_CFG_MODE_IRQ (1U << 5)

#define APPLE_SPI_PIN 0x00cU
#define APPLE_SPI_PIN_CS (1U << 1)

#define APPLE_SPI_TXDATA 0x010U
#define APPLE_SPI_RXDATA 0x020U
#define APPLE_SPI_CLKDIV 0x030U
#define APPLE_SPI_CLKDIV_MAX 0x7ffU
#define APPLE_SPI_RXCNT 0x034U
#define APPLE_SPI_TXCNT 0x04cU

#define APPLE_SPI_FIFOSTAT 0x10cU
#define APPLE_SPI_FIFOSTAT_TX_LEVEL_MASK (0xffU << 8)
#define APPLE_SPI_FIFOSTAT_RX_LEVEL_MASK (0xffU << 24)

#define APPLE_SPI_IE_XFER 0x130U
#define APPLE_SPI_IF_XFER 0x134U
#define APPLE_SPI_XFER_RX_COMPLETE (1U << 0)
#define APPLE_SPI_XFER_TX_COMPLETE (1U << 1)

#define APPLE_SPI_IE_FIFO 0x138U
#define APPLE_SPI_IF_FIFO 0x13cU
#define APPLE_SPI_FIFO_RX_THRESHOLD (1U << 4)
#define APPLE_SPI_FIFO_TX_THRESHOLD (1U << 5)
#define APPLE_SPI_FIFO_RX_UNDERRUN (1U << 16)
#define APPLE_SPI_FIFO_TX_OVERFLOW (1U << 17)

#define APPLE_SPI_SHIFTCFG 0x150U
#define APPLE_SPI_SHIFTCFG_BITS_MASK (0x3fU << 16)
#define APPLE_SPI_SHIFTCFG_OVERRIDE_CS (1U << 24)

#define APPLE_SPI_PINCFG 0x154U
#define APPLE_SPI_PINCFG_KEEP_CS (1U << 1)
#define APPLE_SPI_PINCFG_CS_IDLE_VALUE (1U << 9)

#define APPLE_SPI_DELAY_PRE 0x160U
#define APPLE_SPI_DELAY_POST 0x168U
#define APPLE_SPI_FIFO_DEPTH 16U

static int
AppleSpiIoIsValid(
    const APPLE_SPI_CONTROLLER_IO *Io
    )
{
    return Io != NULL && Io->Read32 != NULL && Io->Write32 != NULL &&
           Io->GetTimeUs != NULL && Io->StallUs != NULL;
}

static void
AppleSpiUpdate32(
    const APPLE_SPI_CONTROLLER_IO *Io,
    uint32_t Offset,
    uint32_t Clear,
    uint32_t Set
    )
{
    uint32_t value = Io->Read32(Io->Context, Offset);

    value &= ~Clear;
    value |= Set;
    Io->Write32(Io->Context, Offset, value);
}

APPLE_SPI_CONTROLLER_STATUS
AppleSpiControllerInitialize(
    const APPLE_SPI_CONTROLLER_IO *Io,
    uint32_t ReferenceClockHz,
    uint32_t MaximumBusHz
    )
{
    uint32_t divider;

    if (!AppleSpiIoIsValid(Io) || ReferenceClockHz == 0 || MaximumBusHz == 0)
        return AppleSpiControllerInvalidArgument;

    divider = ReferenceClockHz / MaximumBusHz;
    if ((ReferenceClockHz % MaximumBusHz) != 0)
        divider++;
    if (divider == 0 || divider > APPLE_SPI_CLKDIV_MAX)
        return AppleSpiControllerClockOutOfRange;

    Io->Write32(Io->Context, APPLE_SPI_PIN, APPLE_SPI_PIN_CS);
    AppleSpiUpdate32(Io, APPLE_SPI_SHIFTCFG,
                     APPLE_SPI_SHIFTCFG_OVERRIDE_CS, 0);
    AppleSpiUpdate32(Io, APPLE_SPI_PINCFG,
                     APPLE_SPI_PINCFG_CS_IDLE_VALUE,
                     APPLE_SPI_PINCFG_KEEP_CS);
    Io->Write32(Io->Context, APPLE_SPI_CTRL,
                APPLE_SPI_CTRL_RX_RESET | APPLE_SPI_CTRL_TX_RESET);
    Io->Write32(Io->Context, APPLE_SPI_CFG, APPLE_SPI_CFG_MODE_IRQ);
    Io->Write32(Io->Context, APPLE_SPI_IE_FIFO, 0);
    Io->Write32(Io->Context, APPLE_SPI_IE_XFER, 0);
    Io->Write32(Io->Context, APPLE_SPI_DELAY_PRE, 0);
    Io->Write32(Io->Context, APPLE_SPI_DELAY_POST, 0);
    Io->Write32(Io->Context, APPLE_SPI_CLKDIV, divider);
    AppleSpiUpdate32(Io, APPLE_SPI_SHIFTCFG,
                     APPLE_SPI_SHIFTCFG_BITS_MASK, 8U << 16);
    return AppleSpiControllerSuccess;
}

void
AppleSpiControllerSetChipSelect(
    const APPLE_SPI_CONTROLLER_IO *Io,
    int Active
    )
{
    if (!AppleSpiIoIsValid(Io))
        return;

    AppleSpiUpdate32(Io, APPLE_SPI_PIN, APPLE_SPI_PIN_CS,
                     Active ? 0 : APPLE_SPI_PIN_CS);
}

static void
AppleSpiFillTransmitFifo(
    const APPLE_SPI_CONTROLLER_IO *Io,
    const uint8_t **Transmit,
    size_t *Remaining
    )
{
    uint32_t fifo;
    size_t level;
    size_t available;
    size_t count;

    if (*Transmit == NULL || *Remaining == 0)
        return;

    fifo = Io->Read32(Io->Context, APPLE_SPI_FIFOSTAT);
    level = (fifo & APPLE_SPI_FIFOSTAT_TX_LEVEL_MASK) >> 8;
    available = level < APPLE_SPI_FIFO_DEPTH ? APPLE_SPI_FIFO_DEPTH - level : 0;
    count = *Remaining < available ? *Remaining : available;
    while (count-- != 0) {
        Io->Write32(Io->Context, APPLE_SPI_TXDATA, **Transmit);
        (*Transmit)++;
        (*Remaining)--;
    }
}

static void
AppleSpiDrainReceiveFifo(
    const APPLE_SPI_CONTROLLER_IO *Io,
    uint8_t **Receive,
    size_t *Remaining
    )
{
    uint32_t fifo;
    size_t count;

    if (*Receive == NULL || *Remaining == 0)
        return;

    fifo = Io->Read32(Io->Context, APPLE_SPI_FIFOSTAT);
    count = (fifo & APPLE_SPI_FIFOSTAT_RX_LEVEL_MASK) >> 24;
    if (count > *Remaining)
        count = *Remaining;
    while (count-- != 0) {
        **Receive = (uint8_t)Io->Read32(Io->Context, APPLE_SPI_RXDATA);
        (*Receive)++;
        (*Remaining)--;
    }
}

static APPLE_SPI_CONTROLLER_STATUS
AppleSpiWait(
    const APPLE_SPI_CONTROLLER_IO *Io,
    uint32_t FifoFlags,
    uint32_t TransferFlags
    )
{
    uint64_t start;
    int waitStatus;

    if (Io->ResetCompletion != NULL && Io->WaitForCompletion != NULL) {
        Io->ResetCompletion(Io->Context);
        Io->Write32(Io->Context, APPLE_SPI_IE_XFER, TransferFlags);
        Io->Write32(Io->Context, APPLE_SPI_IE_FIFO, FifoFlags);
        waitStatus = Io->WaitForCompletion(
            Io->Context, APPLE_SPI_TRANSFER_TIMEOUT_US);
        Io->Write32(Io->Context, APPLE_SPI_IE_XFER, 0);
        Io->Write32(Io->Context, APPLE_SPI_IE_FIFO, 0);
        return waitStatus == 0 ? AppleSpiControllerSuccess :
            AppleSpiControllerTimeout;
    }

    start = Io->GetTimeUs(Io->Context);

    for (;;) {
        uint32_t fifo = Io->Read32(Io->Context, APPLE_SPI_IF_FIFO);
        uint32_t transfer = Io->Read32(Io->Context, APPLE_SPI_IF_XFER);

        if ((fifo & FifoFlags) != 0 || (transfer & TransferFlags) != 0)
            return AppleSpiControllerSuccess;
        if (Io->GetTimeUs(Io->Context) - start >=
            APPLE_SPI_TRANSFER_TIMEOUT_US)
            return AppleSpiControllerTimeout;
        Io->StallUs(Io->Context, 1);
    }
}

int
AppleSpiControllerServiceInterrupt(
    const APPLE_SPI_CONTROLLER_IO *Io
    )
{
    uint32_t fifo;
    uint32_t transfer;

    if (!AppleSpiIoIsValid(Io))
        return 0;

    fifo = Io->Read32(Io->Context, APPLE_SPI_IF_FIFO) &
        Io->Read32(Io->Context, APPLE_SPI_IE_FIFO);
    transfer = Io->Read32(Io->Context, APPLE_SPI_IF_XFER) &
        Io->Read32(Io->Context, APPLE_SPI_IE_XFER);
    if (fifo == 0 && transfer == 0)
        return 0;

    AppleSpiControllerDisableInterrupts(Io);
    return 1;
}

void
AppleSpiControllerDisableInterrupts(
    const APPLE_SPI_CONTROLLER_IO *Io
    )
{
    if (!AppleSpiIoIsValid(Io))
        return;

    Io->Write32(Io->Context, APPLE_SPI_IE_XFER, 0);
    Io->Write32(Io->Context, APPLE_SPI_IE_FIFO, 0);
}

APPLE_SPI_CONTROLLER_STATUS
AppleSpiControllerTransfer(
    const APPLE_SPI_CONTROLLER_IO *Io,
    const uint8_t *Transmit,
    uint8_t *Receive,
    size_t Length
    )
{
    const uint8_t *transmit = Transmit;
    uint8_t *receive = Receive;
    size_t remainingTransmit;
    size_t remainingReceive;
    uint32_t transferFlags = 0;
    APPLE_SPI_CONTROLLER_STATUS status = AppleSpiControllerSuccess;
    unsigned int retries;
    uint32_t fifoStatus;

    if (!AppleSpiIoIsValid(Io) || Length == 0 || Length > UINT32_MAX ||
        (Transmit == NULL && Receive == NULL))
        return AppleSpiControllerInvalidArgument;

    remainingTransmit = Transmit != NULL ? Length : 0;
    remainingReceive = Receive != NULL ? Length : 0;
    if (Transmit != NULL)
        transferFlags |= APPLE_SPI_XFER_TX_COMPLETE;
    if (Receive != NULL)
        transferFlags |= APPLE_SPI_XFER_RX_COMPLETE;

    Io->Write32(Io->Context, APPLE_SPI_CTRL,
                APPLE_SPI_CTRL_RX_RESET | APPLE_SPI_CTRL_TX_RESET);
    Io->Write32(Io->Context, APPLE_SPI_IF_XFER, UINT32_MAX);
    Io->Write32(Io->Context, APPLE_SPI_IF_FIFO, UINT32_MAX);
    Io->Write32(Io->Context, APPLE_SPI_TXCNT,
                (uint32_t)remainingTransmit);
    Io->Write32(Io->Context, APPLE_SPI_RXCNT,
                (uint32_t)remainingReceive);

    AppleSpiFillTransmitFifo(Io, &transmit, &remainingTransmit);
    Io->Write32(Io->Context, APPLE_SPI_CTRL, APPLE_SPI_CTRL_RUN);
    AppleSpiFillTransmitFifo(Io, &transmit, &remainingTransmit);

    while (transferFlags != 0) {
        uint32_t fifoFlags = 0;

        if (remainingTransmit != 0)
            fifoFlags |= APPLE_SPI_FIFO_TX_THRESHOLD;
        if (remainingReceive != 0)
            fifoFlags |= APPLE_SPI_FIFO_RX_THRESHOLD;

        status = AppleSpiWait(Io, fifoFlags, transferFlags);
        if (status != AppleSpiControllerSuccess)
            goto Stop;

        transferFlags &= ~Io->Read32(Io->Context, APPLE_SPI_IF_XFER);
        AppleSpiFillTransmitFifo(Io, &transmit, &remainingTransmit);
        AppleSpiDrainReceiveFifo(Io, &receive, &remainingReceive);
    }

    for (retries = 0; retries < 100 && remainingReceive != 0; retries++)
        AppleSpiDrainReceiveFifo(Io, &receive, &remainingReceive);

    if (remainingTransmit != 0 || remainingReceive != 0)
        status = AppleSpiControllerIncompleteTransfer;

Stop:
    fifoStatus = Io->Read32(Io->Context, APPLE_SPI_IF_FIFO);
    if ((fifoStatus &
         (APPLE_SPI_FIFO_RX_UNDERRUN | APPLE_SPI_FIFO_TX_OVERFLOW)) != 0)
        status = AppleSpiControllerFifoError;
    Io->Write32(Io->Context, APPLE_SPI_CTRL, 0);
    return status;
}
