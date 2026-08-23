/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define APPLE_SPI_TRANSFER_TIMEOUT_US 200000ULL

typedef uint32_t
(*APPLE_SPI_READ32)(
    void *Context,
    uint32_t Offset
    );

typedef void
(*APPLE_SPI_WRITE32)(
    void *Context,
    uint32_t Offset,
    uint32_t Value
    );

typedef uint64_t
(*APPLE_SPI_GET_TIME_US)(
    void *Context
    );

typedef void
(*APPLE_SPI_STALL_US)(
    void *Context,
    uint32_t Microseconds
    );

typedef void
(*APPLE_SPI_RESET_COMPLETION)(
    void *Context
    );

typedef int
(*APPLE_SPI_WAIT_FOR_COMPLETION)(
    void *Context,
    uint64_t TimeoutUs
    );

typedef struct _APPLE_SPI_CONTROLLER_IO {
    void *Context;
    APPLE_SPI_READ32 Read32;
    APPLE_SPI_WRITE32 Write32;
    APPLE_SPI_GET_TIME_US GetTimeUs;
    APPLE_SPI_STALL_US StallUs;
    APPLE_SPI_RESET_COMPLETION ResetCompletion;
    APPLE_SPI_WAIT_FOR_COMPLETION WaitForCompletion;
} APPLE_SPI_CONTROLLER_IO;

typedef enum _APPLE_SPI_CONTROLLER_STATUS {
    AppleSpiControllerSuccess = 0,
    AppleSpiControllerInvalidArgument,
    AppleSpiControllerClockOutOfRange,
    AppleSpiControllerTimeout,
    AppleSpiControllerFifoError,
    AppleSpiControllerIncompleteTransfer
} APPLE_SPI_CONTROLLER_STATUS;

APPLE_SPI_CONTROLLER_STATUS
AppleSpiControllerInitialize(
    const APPLE_SPI_CONTROLLER_IO *Io,
    uint32_t ReferenceClockHz,
    uint32_t MaximumBusHz
    );

void
AppleSpiControllerSetChipSelect(
    const APPLE_SPI_CONTROLLER_IO *Io,
    int Active
    );

int
AppleSpiControllerServiceInterrupt(
    const APPLE_SPI_CONTROLLER_IO *Io
    );

void
AppleSpiControllerDisableInterrupts(
    const APPLE_SPI_CONTROLLER_IO *Io
    );

APPLE_SPI_CONTROLLER_STATUS
AppleSpiControllerTransfer(
    const APPLE_SPI_CONTROLLER_IO *Io,
    const uint8_t *Transmit,
    uint8_t *Receive,
    size_t Length
    );
